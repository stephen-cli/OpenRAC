// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <stdexcept>

#include "assets/geometry/shrub_lighting.h"
#include "common/log.h"
#include "common/prefetch.h"
#include "common/stats.h"
#include "renderer/gl/gl.h"
#include "renderer/settings/render_opt.h"
#include "renderer/world/gl_world.h"
#include "renderer_shaders.h"
#include "scene/hero_shadow.h"
#include "scene/level_renderer.h"
#include "scene/level_renderer_internal.h"
#include "scene/moby_passes.h"
#include "scene/shadow_atlas.h"
#include "scene_shaders.h"
#if defined(OPENRAC_VULKAN)
#include "renderer/vulkan/vkgl.h"
#endif

namespace openrac::scene {
using namespace openrac::gl;
using namespace render_detail;

// Points attribute 0 of the bound vertex array at the positions: the tight buffer of their own
// (vertex-position-stream), so that depth-only passes and a tile GPU's binning read 12 bytes a
// vertex, or the wide vertex.
void LevelScene::point_positions() const {
    if (m_position_stream) {
        glBindBuffer(GL_ARRAY_BUFFER, m_positions);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), offset(0));
    } else {
        glBindBuffer(GL_ARRAY_BUFFER, m_vertices);
        glVertexAttribPointer(
            0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), offset(offsetof(Vertex, position))
        );
    }
}

// Follows vertex-position-stream when it is switched while a level is loaded (the Graphics sweep,
// the equivalence test): every vertex array made so far is pointed again.
void LevelScene::sync_position_stream() {
    const bool wanted =
        m_positions != 0
        && renderer::render_opt::enabled(renderer::render_opt::Opt::VertexPositionStream);
    if (wanted == m_position_stream) {
        return;
    }
    m_position_stream = wanted;
    const auto point = [this](unsigned vao) {
        if (vao != 0) {
            glBindVertexArray(vao);
            point_positions();
        }
    };
    for (const auto* all : {&m_groups, &m_idle}) {
        for (const auto& groups : *all) {
            for (const Group& g : groups) {
                point(g.vao);
                point(g.camera_vao);
                point(g.pvs_vao);
            }
        }
    }
    point(m_shadow_compact.vao);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

// A class model's vertex array: the level's vertices and indices, and an instance buffer of its own
// (empty until fill_group).
LevelScene::Group LevelScene::make_group(std::uint32_t model) {
    Group g;
    g.model = model;
    glGenVertexArrays(1, &g.vao);
    glBindVertexArray(g.vao);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m_indices);
    constexpr auto kStride = static_cast<GLsizei>(sizeof(Vertex));
    glEnableVertexAttribArray(0);
    point_positions();
    glBindBuffer(GL_ARRAY_BUFFER, m_vertices);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, kStride, offset(offsetof(Vertex, normal)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, kStride, offset(offsetof(Vertex, uv)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, kStride, offset(offsetof(Vertex, colour)));
    glEnableVertexAttribArray(10);
    glVertexAttribIPointer(10, 4, GL_UNSIGNED_BYTE, kStride, offset(offsetof(Vertex, joints)));
    glEnableVertexAttribArray(12);
    glVertexAttribPointer(12, 1, GL_FLOAT, GL_FALSE, kStride, offset(offsetof(Vertex, light_slot)));
    glEnableVertexAttribArray(11);
    glVertexAttribPointer(11, 4, GL_FLOAT, GL_FALSE, kStride, offset(offsetof(Vertex, weights)));
    glGenBuffers(1, &g.instances);
    glBindBuffer(GL_ARRAY_BUFFER, g.instances);
    constexpr auto kInstanceStride = static_cast<GLsizei>(sizeof(InstanceData));
    for (GLuint column = 0; column < 4; ++column) {
        glEnableVertexAttribArray(4 + column);
        glVertexAttribPointer(
            4 + column,
            4,
            GL_FLOAT,
            GL_FALSE,
            kInstanceStride,
            offset(std::size_t{column} * 4 * sizeof(float))
        );
        glVertexAttribDivisor(4 + column, 1);
    }
    glEnableVertexAttribArray(8);
    glVertexAttribPointer(
        8, 4, GL_FLOAT, GL_FALSE, kInstanceStride, offset(offsetof(InstanceData, tint))
    );
    glVertexAttribDivisor(8, 1);
    glEnableVertexAttribArray(9);
    glVertexAttribPointer(
        9, 1, GL_FLOAT, GL_FALSE, kInstanceStride, offset(offsetof(InstanceData, palette))
    );
    glVertexAttribDivisor(9, 1);
    glEnableVertexAttribArray(13);
    glVertexAttribPointer(
        13, 1, GL_FLOAT, GL_FALSE, kInstanceStride, offset(offsetof(InstanceData, lights))
    );
    glVertexAttribDivisor(13, 1);
    glEnableVertexAttribArray(14);
    glVertexAttribPointer(
        14, 4, GL_FLOAT, GL_FALSE, kInstanceStride, offset(offsetof(InstanceData, moby_light))
    );
    glVertexAttribDivisor(14, 1);
    glEnableVertexAttribArray(15);
    glVertexAttribPointer(
        15, 4, GL_FLOAT, GL_FALSE, kInstanceStride, offset(offsetof(InstanceData, moby_ambient))
    );
    glVertexAttribDivisor(15, 1);
    return g;
}

// A group's instances, sent to its buffer. `usage`: GL_STATIC_DRAW for the level's own, sent once;
// GL_STREAM_DRAW for the live ones, sent again every frame (the driver then gives the buffer new
// storage rather than wait for the frame still drawing from the old one).
void LevelScene::fill_group(Group& g, const std::vector<InstanceData>& list, unsigned usage) {
    g.count = static_cast<int>(list.size());
    glBindBuffer(GL_ARRAY_BUFFER, g.instances);
    glBufferData(
        GL_ARRAY_BUFFER,
        static_cast<GLsizeiptr>(list.size() * sizeof(InstanceData)),
        list.data(),
        usage
    );
}

// Returns whether every instance of `instances` is opaque and lit as scenery, so that the opaque
// shadow shader (no texture, no discard) may draw the group's opaque faces.
bool LevelScene::solid_shadow_instances(const std::vector<InstanceData>& instances) {
    return std::all_of(instances.begin(), instances.end(), [](const InstanceData& data) {
        return std::isfinite(data.tint[3]) && data.tint[3] >= 1.0f && data.moby_light[3] <= 0.5f;
    });
}

// Returns OPENRAC_MOBY_SPHERE_CULL_OFF's switch: animated mobys left unbounded.
bool LevelScene::moby_sphere_culling_off() {
    static const bool& off = stats::probe(
        "OPENRAC_MOBY_SPHERE_CULL_OFF",
        "Profiling reference: leave animated mobys unbounded (next upload)"
    );
    return off;
}

// Returns whether the palette texture's texels `sent` (`texels` of them) are `matrices` followed
// by zeros, bit for bit: what set_palette would send again.
bool LevelScene::same_palette(
    const std::vector<JointColumns>& matrices,
    const std::vector<JointColumns>& sent,
    std::size_t texels
) {
    // Another size: another texture's worth.
    if (sent.size() != texels || matrices.size() > texels) {
        return false;
    }

    const std::size_t bytes = matrices.size() * sizeof(JointColumns);

    // The joints themselves.
    if (std::memcmp(matrices.data(), sent.data(), bytes) != 0) {
        return false;
    }

    // The rest of the last row, zeros when it was sent.
    const JointColumns zero{};
    return std::all_of(
        sent.begin() + static_cast<std::ptrdiff_t>(matrices.size()),
        sent.end(),
        [&](const JointColumns& texel) { return std::memcmp(&texel, &zero, sizeof(zero)) == 0; }
    );
}

// Returns the key build_groups groups `instance` by: its class model, its blend and whether it
// is a gameplay subject and casts the hero's shadow.
std::uint32_t LevelScene::group_key(const Instance& instance) {
    return instance.model << 6 | (instance.floats_on_water ? 32u : 0u)
           | (instance.gameplay_essential ? 16u : 0u)
           | (static_cast<std::uint32_t>(instance.blend & 7) << 1)
           | (instance.hero_shadow_caster ? 1u : 0u);
}

// Returns `instance` as the vertex shader's per-instance attributes take it.
LevelScene::InstanceData LevelScene::instance_data(const Instance& instance) {
    InstanceData data{};
    write_instance_data(instance, data);
    return data;
}

// The same into `data`, every number of it: where the attributes are kept, without a copy made
// on the way.
void LevelScene::write_instance_data(const Instance& instance, InstanceData& data) {
    std::copy(instance.matrix.begin(), instance.matrix.end(), data.matrix);
    std::copy(instance.tint.begin(), instance.tint.end(), data.tint);
    data.palette = static_cast<float>(instance.palette);
    data.lights = static_cast<float>(instance.lights);
    std::copy(instance.moby_light.begin(), instance.moby_light.end(), data.moby_light);
    std::copy(instance.moby_ambient.begin(), instance.moby_ambient.end(), data.moby_ambient);
}

// Returns the world bounds of one instance of `shape` with `data`: the shape's box through the
// instance's matrix for a rigid mesh, its world `sphere` for an animated one (unless `sphere_off`),
// padded; invalid (unbounded) when either cannot be trusted.
LevelScene::CasterBounds LevelScene::instance_bounds(
    const Model& shape,
    const InstanceData& data,
    const std::array<float, 4>& sphere,
    bool sphere_off,
    bool floats_on_water
) {
    // Every number is a local of its own and the bounds are written once, at the end: with the
    // matrix copied and the bounds kept where they are returned, each was read back out of
    // memory just written, a corner after a corner, and a moby's bounds took the PS3 2.5 us.
    // The sums are the same ones in the same order (renderer::transform_point's).
    const float* const m = data.matrix;
    const float min0 = shape.min[0], min1 = shape.min[1], min2 = shape.min[2];
    const float max0 = shape.max[0], max1 = shape.max[1], max2 = shape.max[2];
    const bool ordered0 = min0 <= max0, ordered1 = min1 <= max1, ordered2 = min2 <= max2;
    float low0 = 3e38f, low1 = 3e38f, low2 = 3e38f;
    float high0 = -3e38f, high1 = -3e38f, high2 = -3e38f;
    bool valid = data.palette < 0 && ordered0;
    valid = valid && m[3] == 0 && m[7] == 0 && m[11] == 0 && m[15] == 1;
    const float m0 = m[0], m1 = m[1], m2 = m[2], m4 = m[4], m5 = m[5], m6 = m[6];
    const float m8 = m[8], m9 = m[9], m10 = m[10], m12 = m[12], m13 = m[13], m14 = m[14];
    for (int corner = 0; corner < 8 && valid; ++corner) {
        const float x = (corner & 1) ? max0 : min0;
        const float y = (corner & 2) ? max1 : min1;
        const float z = (corner & 4) ? max2 : min2;
        const float p0 = m0 * x + m4 * y + m8 * z + m12;
        const float p1 = m1 * x + m5 * y + m9 * z + m13;
        const float p2 = m2 * x + m6 * y + m10 * z + m14;
        valid = valid && std::isfinite(p0) && ordered0 && std::isfinite(p1) && ordered1
                && std::isfinite(p2) && ordered2;
        low0 = std::min(low0, p0);
        high0 = std::max(high0, p0);
        low1 = std::min(low1, p1);
        high1 = std::max(high1, p1);
        low2 = std::min(low2, p2);
        high2 = std::max(high2, p2);
    }
    if (data.palette >= 0 && !sphere_off && data.moby_light[3] <= 1.5f) {
        const float s0 = sphere[0], s1 = sphere[1], s2 = sphere[2], radius = sphere[3];
        valid = radius > 0 && std::isfinite(s0) && std::isfinite(s1) && std::isfinite(s2)
                && std::isfinite(radius);
        // An axis after one that is not finite is left as it was.
        if (valid) {
            low0 = s0 - radius;
            high0 = s0 + radius;
            valid = std::isfinite(low0) && std::isfinite(high0);
        }
        if (valid) {
            low1 = s1 - radius;
            high1 = s1 + radius;
            valid = std::isfinite(low1) && std::isfinite(high1);
        }
        if (valid) {
            low2 = s2 - radius;
            high2 = s2 + radius;
            valid = std::isfinite(low2) && std::isfinite(high2);
        }
    }
    if (valid) {
        const float pad0 = .001f + 1e-6f * std::max(std::abs(low0), std::abs(high0));
        low0 -= pad0;
        high0 += pad0;
        const float pad1 = .001f + 1e-6f * std::max(std::abs(low1), std::abs(high1));
        low1 -= pad1;
        high1 += pad1;
        const float pad2 = .001f + 1e-6f * std::max(std::abs(low2), std::abs(high2));
        low2 -= pad2;
        high2 += pad2;
    }
    if (floats_on_water && valid) {
        // Enclose any rigid tilt about the anchor, plus the maximum wave height.
        const float extent0 = std::max(std::abs(low0 - m12), std::abs(high0 - m12));
        const float extent1 = std::max(std::abs(low1 - m13), std::abs(high1 - m13));
        const float extent2 = std::max(std::abs(low2 - m14), std::abs(high2 - m14));
        float radius_squared = 0;
        radius_squared += extent0 * extent0;
        radius_squared += extent1 * extent1;
        radius_squared += extent2 * extent2;
        const float radius = std::sqrt(radius_squared);
        const float flat = radius + 0.f;
        const float tall = radius + 1.f;
        low0 = m12 - flat;
        high0 = m12 + flat;
        low1 = m13 - flat;
        high1 = m13 + flat;
        low2 = m14 - tall;
        high2 = m14 + tall;
    }
    CasterBounds bounds;
    bounds.low = {low0, low1, low2};
    bounds.high = {high0, high1, high2};
    bounds.valid = valid;
    return bounds;
}

// Returns `bounds` as the GPU culling takes them, with the instance's PVS word and its flags
// (valid box, UI layer).
renderer::GpuCullBounds LevelScene::gpu_cull_bounds(
    const CasterBounds& bounds, const InstanceData& data, std::uint16_t occlusion
) {
    return {
        bounds.low,
        bounds.high,
        occlusion,
        (bounds.valid ? 1u : 0u) | (data.moby_light[3] > 1.5f ? 2u : 0u)
    };
}

void LevelScene::test_by_backend(Layer layer, const renderer::GpuCullView& view) {
    BackendTest& test = m_backend_tests[static_cast<std::size_t>(layer)];
    if (test.stale) {
        test.bounds.clear();
        test.first.clear();
        test.arrays.clear();
        test.counts.clear();
        test.places.clear();
        test.usable = true;
        for (const Group& g : m_groups[static_cast<std::size_t>(layer)]) {
            test.usable = test.usable && g.gpu_bounds.size() == static_cast<std::size_t>(g.count);
            test.first.push_back(static_cast<std::uint32_t>(test.bounds.size()));
            test.arrays.push_back(g.vao);
            test.counts.push_back(g.count);
            test.places.push_back(g.record_place);
            test.bounds.insert(test.bounds.end(), g.gpu_bounds.begin(), g.gpu_bounds.end());
        }
        if (glPassTableOPENRAC != nullptr && backend_culls(layer)) {
            glPassTableOPENRAC(
                static_cast<GLuint>(layer),
                test.usable ? static_cast<GLsizei>(test.first.size()) : 0,
                test.arrays.data(),
                test.counts.data(),
                test.first.data(),
                test.places.data()
            );
        }
        // The bytes from a multiple of 128, with room to the next multiple of 16 after them.
        test.room.assign(test.bounds.size() + 127 + 16, 0);
        const auto at = reinterpret_cast<std::uintptr_t>(test.room.data());
        test.seen = test.room.data() + (128 - at % 128) % 128;
        test.stale = false;
        test.tested = false;
    }
    if (!test.usable || test.bounds.empty()) {
        return;
    }
    const bool same = test.tested && test.view.planes == view.planes && test.view.pvs == view.pvs
                      && test.view.plane_count == view.plane_count
                      && test.view.use_pvs == view.use_pvs;
    if (same) {
        return;
    }
    glTestInstancesOPENRAC(
        test.bounds.data(), static_cast<GLsizei>(test.bounds.size()), &view, test.seen
    );
    test.view = view;
    test.tested = true;
}

void LevelScene::drop_draw_records(Layer layer) {
    m_drawless[static_cast<std::size_t>(layer)].clear();
    if (glDropDrawRecordsOPENRAC != nullptr) {
        glDropDrawRecordsOPENRAC(first_draw_record(layer), kDrawRecordsALayer);
    }
}

void LevelScene::drop_group_records(Layer layer, std::uint32_t place) {
    auto& drawless = m_drawless[static_cast<std::size_t>(layer)];
    const std::uint32_t stride = m_record_stride[static_cast<std::size_t>(layer)];
    for (std::uint32_t pass = 0; pass < 3; ++pass) {
        const std::uint32_t at = pass * stride + place;
        if (at < drawless.size()) {
            drawless[at] = 0;
        }
        if (glDropDrawRecordsOPENRAC != nullptr && at < kDrawRecordsALayer) {
            glDropDrawRecordsOPENRAC(first_draw_record(layer) + at, 1);
        }
    }
}

// Instances grouped by class model and blend (Instance::blend), in first-seen order. The lists
// are kept between calls (a live layer is grouped again every frame).
void LevelScene::clear_group_lists() {
    for (auto& group : m_grouping) {
        group.instances.clear();
        group.floating_ids.clear();
        group.spheres.clear();
        group.occlusion.clear();
        group.sources.clear();
    }
}

void LevelScene::build_groups(Layer layer, const std::vector<Instance>& instances, bool live) {
    m_backend_tests[static_cast<std::size_t>(layer)].stale = true;
    if (backend_culls(layer) || layer == Layer::Terrain) {
        drop_draw_records(layer);
    }
    m_records_serial[static_cast<std::size_t>(layer)] = 0;
    clear_group_lists();
    std::size_t used = 0;
    m_group_of_key.clear();
    const stats::Scope part("group lists");

    // Each instance into the list of its key, a new list for a key not seen yet (first-seen order).
    // Instances of one class come together more often than not: the key of the one before is
    // not looked up again.
    bool any = false;
    std::uint32_t last_key = 0;
    std::size_t at = 0;
    for (const Instance& instance : instances) {
        const std::uint32_t key = group_key(instance);
        if (!any || key != last_key) {
            const auto [found, fresh] = m_group_of_key.try_emplace(key, used);
            at = found->second;

            // A key not seen yet this call: the next list, made the first time it is needed.
            if (fresh) {
                if (used == m_grouping.size()) {
                    m_grouping.emplace_back();
                }
                m_grouping[used++].key = key;
            }
            any = true;
            last_key = key;
        }

        InstanceGroup& list = m_grouping[at];
        write_instance_data(instance, list.instances.emplace_back());
        if (instance.floats_on_water) {
            list.floating_ids.push_back(instance.temporal_id);
        }
        list.spheres.push_back(instance.world_sphere);
        list.occlusion.push_back(instance.occlusion);
    }
    make_groups(layer, used, live, nullptr);
}

// A scenery layer is grouped again whenever one of its instances passes its draw distance
// (choose_scenery): Kerwan's ties are some 5,000 in some 150 groups, of which one or two change.
// Listed by number, an instance is neither copied (resident_scenery) nor made into its attributes
// unless its group is made again, and a group of the numbers it held is kept without comparing
// its instances. Its records are numbered by its key and kept with it (make_groups): those of
// the whole layer were made again over the next four frames, 1-2 ms more each.
void LevelScene::build_scenery_groups(Layer layer, std::size_t k) {
    const Scenery& scenery = m_scenery[k];
    const MovedScenery& moved = m_moved[k];
    m_backend_tests[static_cast<std::size_t>(layer)].stale = true;
    auto& records_serial = m_records_serial[static_cast<std::size_t>(layer)];
    if (backend_culls(layer) && records_serial != scenery.serial) {
        drop_draw_records(layer);
        records_serial = scenery.serial;
    }
    clear_group_lists();
    std::size_t used = 0;
    {
        const stats::Scope part("group lists");
        m_list_of_key.assign(scenery.keys.size(), -1);
        // resident_scenery's instances, in its order.
        for (std::size_t i = 0; i < scenery.source.size(); ++i) {
            if ((!scenery.drawn.empty() && scenery.drawn[i] == 0)
                || (i < moved.state.size() && moved.state[i] != 0)) {
                continue;
            }
            std::int32_t& at = m_list_of_key[scenery.key_of[i]];
            if (at < 0) {
                if (used == m_grouping.size()) {
                    m_grouping.emplace_back();
                }
                m_grouping[used].key = scenery.keys[scenery.key_of[i]];
                m_grouping[used].key_number = scenery.key_of[i];
                at = static_cast<std::int32_t>(used++);
            }
            m_grouping[static_cast<std::size_t>(at)].sources.push_back(
                static_cast<std::uint32_t>(i)
            );
        }
    }
    make_groups(layer, used, false, &scenery);
}

void LevelScene::make_groups(Layer layer, std::size_t used, bool live, const Scenery* scenery) {
    const bool sphere_off = moby_sphere_culling_off();
    auto& groups = m_groups[static_cast<std::size_t>(layer)];
    auto& idle = m_idle[static_cast<std::size_t>(layer)];
    const stats::Scope part("group buffers and bounds");
    const bool records_by_key = scenery != nullptr
                                && m_records_serial[static_cast<std::size_t>(layer)]
                                       == scenery->serial;
    m_record_stride[static_cast<std::size_t>(layer)] =
        static_cast<std::uint32_t>(records_by_key ? scenery->keys.size() : used);
    // The key an idle group was last built of (group_key).
    const auto key_of = [](const Group& g) {
        return g.model << 6 | (g.floats_on_water ? 32u : 0u) | (g.gameplay_essential ? 16u : 0u)
               | static_cast<std::uint32_t>(g.blend & 7) << 1 | (g.hero_shadow_caster ? 1u : 0u);
    };
    // The idle groups' keys, worked out once and kept in step with the groups: a fight leaves
    // a hundred idle groups, and each list looked through them working each one's key out.
    m_idle_keys.clear();
    for (const Group& g : idle) {
        m_idle_keys.push_back(key_of(g));
    }
    for (std::size_t i = 0; i < used; ++i) {
        const std::uint32_t key = m_grouping[i].key;
        const std::uint32_t model = key >> 6;
        // A live layer draws the same classes frame after frame: each keeps its vertex array and
        // buffer, and only the instances are sent again. A list takes the idle group last built
        // of its key. A model drawn in two groups (some of its mobys fading at their draw
        // distance) had them taken by model alone, the first idle one: the two changed places
        // with the lists' order, neither was as it was, and each was drawn with the other's
        // vertex array, which ends the backend's records of both (on Rilgar's docks five to
        // nine groups a frame were drawn into their records again, some 0.1 ms each).
        auto kept_key = std::find(m_idle_keys.begin(), m_idle_keys.end(), key);
        if (kept_key == m_idle_keys.end()) {
            // None of its key: another of its model, unless a list to come is of that one's key.
            const auto free_of_model = [&](std::uint32_t was) {
                if (was >> 6 != model) {
                    return false;
                }
                for (std::size_t later = i + 1; later < used; ++later) {
                    if (m_grouping[later].key == was) {
                        return false;
                    }
                }
                return true;
            };
            kept_key = std::find_if(m_idle_keys.begin(), m_idle_keys.end(), free_of_model);
        }
        Group g;
        if (kept_key != m_idle_keys.end()) {
            const auto kept = idle.begin() + (kept_key - m_idle_keys.begin());
            g = std::move(*kept);
            if (kept != idle.end() - 1) {
                *kept = std::move(idle.back());
                *kept_key = m_idle_keys.back();
            }
            idle.pop_back();
            m_idle_keys.pop_back();
        } else {
            g = make_group(model);
        }
        const int blend = static_cast<int>((m_grouping[i].key >> 1) & 7);
        const bool hero_shadow_caster = (m_grouping[i].key & 1) != 0;
        const bool gameplay_essential = (m_grouping[i].key & 16) != 0;
        const bool floats_on_water = (m_grouping[i].key & 32) != 0;
        // A static layer is set again whenever one of its instances passes its draw distance
        // (choose_scenery), and most of its groups hold the instances they held: such a group
        // is kept as it is, its buffer, its bounds and its culled lists with it. A live layer's
        // too: the mobys are grouped again whenever one comes or goes, and the groups of the
        // ones that stand still (crates, lamps, a vendor) are what they were. (Vulkan's groups
        // are registered with their bounds below and are made again.)
        auto& listed = m_grouping[i];
        // A scenery group built of the same numbers of the same source holds these instances;
        // otherwise its lists are made of them, as build_groups' are.
        const bool same_sources = scenery != nullptr && g.built_serial == scenery->serial
                                  && g.built_sources == listed.sources;
        const auto list_sources = [&] {
            for (const std::uint32_t n : listed.sources) {
                const Instance& instance = scenery->source[n];
                write_instance_data(instance, listed.instances.emplace_back());
                if (instance.floats_on_water) {
                    listed.floating_ids.push_back(instance.temporal_id);
                }
                listed.spheres.push_back(instance.world_sphere);
                listed.occlusion.push_back(instance.occlusion);
            }
        };
        if (scenery != nullptr && !same_sources) {
            list_sources();
        }
        const bool as_it_was =
            layer != Layer::Animated && !gl::is_vulkan() && g.count > 0
            && g.blend == blend && g.hero_shadow_caster == hero_shadow_caster
            && g.gameplay_essential == gameplay_essential && g.floats_on_water == floats_on_water
            && g.built_sphere_off == sphere_off
            && (same_sources
                || (g.cpu_instances.size() == listed.instances.size()
                    && std::memcmp(
                           g.cpu_instances.data(),
                           listed.instances.data(),
                           listed.instances.size() * sizeof(InstanceData)
                       ) == 0
                    && g.floating_ids == listed.floating_ids && g.occlusion == listed.occlusion
                    && g.built_spheres == listed.spheres));
        g.built_serial = scenery != nullptr ? scenery->serial : 0;
        if (scenery != nullptr && !same_sources) {
            g.built_sources = listed.sources;
        }
        g.record_place = static_cast<std::uint32_t>(records_by_key ? listed.key_number : i);
        if (as_it_was) {
            groups.push_back(std::move(g));
            continue;
        }
        if (records_by_key) {
            drop_group_records(layer, g.record_place);
        }
        if (same_sources) {
            list_sources();  // the same instances, made again for another reason
        }
        // Rigid meshes keep their tighter native boxes. Animated meshes use the
        // game's current world sphere, never their bind-pose box. Missing or
        // malformed spheres remain unbounded. Refresh on every instance upload.
        //
        // A live layer is grouped again on most frames (a moby comes or goes), and most of its
        // instances are where they were: one with the attributes and the sphere the group held
        // at its place keeps the bounds made of them, and a group all of whose instances are
        // such has them in its buffer already.
        const bool bounds_stand =
            g.built_sphere_off == sphere_off && g.floats_on_water == floats_on_water
            && g.caster_bounds.size() == g.cpu_instances.size()
            && g.built_spheres.size() == g.cpu_instances.size();
        bool buffer_stands = static_cast<std::size_t>(g.count) == listed.instances.size()
                             && g.cpu_instances.size() == listed.instances.size();
        m_bounds_made.clear();
        m_bounds_made.reserve(listed.instances.size());
        for (std::size_t n = 0; n < listed.instances.size(); ++n) {
            const bool held =
                n < g.cpu_instances.size()
                && std::memcmp(&g.cpu_instances[n], &listed.instances[n], sizeof(InstanceData)) == 0;
            buffer_stands = buffer_stands && held;
            if (held && bounds_stand && g.built_spheres[n] == listed.spheres[n]) {
                m_bounds_made.push_back(g.caster_bounds[n]);
            } else {
                m_bounds_made.push_back(instance_bounds(
                    m_models[model], listed.instances[n], listed.spheres[n], sphere_off,
                    floats_on_water
                ));
            }
        }
        g.caster_bounds.swap(m_bounds_made);
        g.blend = blend;
        g.hero_shadow_caster = hero_shadow_caster;
        g.gameplay_essential = gameplay_essential;
        g.floats_on_water = floats_on_water;
        g.built_spheres = listed.spheres;
        g.built_sphere_off = sphere_off;
        if (!buffer_stands) {
            fill_group(g, m_grouping[i].instances, live ? GL_STREAM_DRAW : GL_STATIC_DRAW);
            g.cpu_instances = m_grouping[i].instances;
        }
        g.floating_ids = m_grouping[i].floating_ids;
        g.shadow_solid_instances = solid_shadow_instances(g.cpu_instances);
        g.camera_valid = false;
        g.pvs_valid = false;
        g.occlusion = m_grouping[i].occlusion;
        g.gpu_bounds.clear();
        const bool native_gpu_bounds = gl::is_vulkan() || backend_tests(layer);
        if (native_gpu_bounds) {
            g.gpu_bounds.reserve(g.cpu_instances.size());
        }
        g.overlay_instances = false;
        for (std::size_t n = 0; n < g.cpu_instances.size(); ++n) {
            g.overlay_instances = g.overlay_instances || g.cpu_instances[n].moby_light[3] > 1.5f;
            if (native_gpu_bounds) {
                g.gpu_bounds.push_back(
                    gpu_cull_bounds(g.caster_bounds[n], g.cpu_instances[n], g.occlusion[n])
                );
            }
        }
        g.shadow_geometry_bounds.clear();
        if (layer != Layer::Mobys && g.cpu_instances.size() == 1 && !g.floats_on_water) {
            for (const auto& chunk : m_shadow_geometry[m_opaque[g.model]]) {
                Model shape;
                shape.min = chunk.low;
                shape.max = chunk.high;
                auto bound = instance_bounds(shape, g.cpu_instances[0], {}, true, false);
                bound.valid &= chunk.bounded;
                g.shadow_geometry_bounds.push_back(bound);
            }
        }

        // Aggregate the same conservative bounds used by per-instance tests. Animated scenery
        // rebuilds these each frame, so it can use the normal group-level camera rejection too.
        g.bounded = false;
        if ((!live || layer == Layer::Animated)
            && std::all_of(
                g.caster_bounds.begin(), g.caster_bounds.end(), [](const CasterBounds& b) {
                    return b.valid;
                }
            )) {
            constexpr float kHuge = 3.0e38f;
            g.low = {kHuge, kHuge, kHuge};
            g.high = {-kHuge, -kHuge, -kHuge};
            for (const auto& bound : g.caster_bounds) {
                for (int k = 0; k < 3; ++k) {
                    g.low[k] = std::min(g.low[k], bound.low[k]);
                    g.high[k] = std::max(g.high[k], bound.high[k]);
                }
            }
            g.bounded = g.count > 0;
        }

#if defined(OPENRAC_VULKAN)
        // A static group's instances change only when the layer is set again: registered then, a
        // view's GPU batch of them sends only the view (gpu-resident-instances, RENDER_PERF.md).
        if (!live && native_gpu_bounds
            && renderer::render_opt::enabled(renderer::render_opt::Opt::GpuResidentInstances)) {
            vkgl::gpu_register_instances(g.instances, g.gpu_bounds);
        }
#endif

        groups.push_back(std::move(g));
    }
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

renderer::GpuInstanceBatch LevelScene::gpu_batch(
    const Group& group, const renderer::GpuCullView& view
) {
    static_assert(sizeof(InstanceData) == 120);
#if defined(OPENRAC_VULKAN)
    return vkgl::gpu_instances(group.instances, group.gpu_bounds, view);
#else
    (void)group;
    (void)view;
    return {};
#endif
}

void LevelScene::submit_instances(
    renderer::GpuInstanceBatch batch, unsigned first, unsigned count, int instances
) {
    // The settings sweep's experiment: the draw is kept, its triangles are not.
    if (m_sweep_one_triangle) {
        count = std::min(count, 3u);
    }
#if defined(OPENRAC_VULKAN)
    if (batch) {
        if (!vkgl::draw_gpu_instances(batch, first, count)) {
            throw std::runtime_error("GPU instance batch expired before draw submission");
        }
        return;
    }
#else
    (void)batch;
#endif
    glDrawElementsInstanced(
        GL_TRIANGLES,
        static_cast<GLsizei>(count),
        GL_UNSIGNED_INT,
        offset(first * sizeof(std::uint32_t)),
        instances
    );
}

void LevelScene::set_variant(int number) {
    if (m_variant_image < 0 || number < 0
        || static_cast<std::size_t>(number) >= m_variants.size()) {
        return;
    }
    m_textures[static_cast<std::size_t>(m_variant_image)] =
        m_variants[static_cast<std::size_t>(number)];
}

void LevelScene::set_instances(Layer layer, const std::vector<Instance>& source) {
    set_layer(layer, source, nullptr);
}

void LevelScene::set_scenery(std::size_t k) {
#ifdef OPENRAC_LIGHT_AUTHORING
    // The lighting tools are handed the instances themselves.
    set_instances(kSceneryLayers[k], resident_scenery(k));
#else
    static const std::vector<Instance> kListedByNumber;
    set_layer(kSceneryLayers[k], kListedByNumber, &m_scenery[k]);
#endif
}

// `scenery`: the layer's instances are its resident ones (build_scenery_groups), not `source`.
void LevelScene::set_layer(
    Layer layer, const std::vector<Instance>& source, const Scenery* scenery
) {
#ifdef OPENRAC_LIGHT_AUTHORING
    if (m_lighting) {
        m_lighting->prepare_instances(layer, source);
    }
    std::vector<Instance> drawable;
    const bool has_emitters =
        std::any_of(source.begin(), source.end(), [](const auto& i) { return i.lighting_only; });
    if (has_emitters) {
        std::copy_if(source.begin(), source.end(), std::back_inserter(drawable), [](const auto& i) {
            return !i.lighting_only;
        });
    }
    const auto& instances = has_emitters ? drawable : source;
#else
    const auto& instances = source;
#endif
    // The animated-scenery pass submits an empty layer even in levels without
    // animated scenery. No casters changed when that layer was already empty.
    // Removing a nonempty layer must still rebuild it and invalidate cached depth.
    const auto none_resident = [&] {
        const std::size_t k = static_cast<std::size_t>(scenery - m_scenery.data());
        for (std::size_t i = 0; i < scenery->source.size(); ++i) {
            if ((scenery->drawn.empty() || scenery->drawn[i] != 0)
                && (i >= m_moved[k].state.size() || m_moved[k].state[i] == 0)) {
                return false;
            }
        }
        return true;
    };
    if (layer != Layer::Mobys && m_groups[static_cast<std::size_t>(layer)].empty()
        && (scenery != nullptr ? none_resident() : instances.empty())) {
        return;
    }
    // The CPU time of handing the scene a layer's instances (the moby layer's, every frame).
    const stats::Scope pass(layer == Layer::Mobys ? "moby instances" : "layer instances");
    m_camera_visibility[static_cast<std::size_t>(layer)].recording = 0;
    if (layer == Layer::Mobys) {
        m_wetness_hero.reset();
        for (const auto& instance : instances) {
            if (instance.hero_shadow_anchor) {
                m_wetness_hero = instance;
                break;
            }
        }
        m_hero_centre.reset();
        for (const auto& instance : instances) {
            if (instance.hero_shadow_caster && instance.moby_light[3] < 1.5f
                && instance.tint[3] > 0) {
                m_hero_centre =
                    renderer::Vec3{instance.matrix[12], instance.matrix[13], instance.matrix[14]};
                break;
            }
        }
        // The body remains the projection anchor even when equipment is submitted first.
        for (const auto& instance : instances) {
            if (instance.hero_shadow_anchor && instance.hero_shadow_caster) {
                m_hero_centre =
                    renderer::Vec3{instance.matrix[12], instance.matrix[13], instance.matrix[14]};
                break;
            }
        }
    }
    // Static instances set again: the static shadow cache's cascades no longer hold them.
    if (layer != Layer::Mobys) {
        ++m_static_generation;
    }
    if (layer == Layer::Shrubs) {
        m_shrub_places_stale = true;
    }

    // The same mobys in the same order as the last time (between two ticks, or a tick that changed
    // no membership): their poses are written into the groups they are in (moby-pose-in-place).
    if (layer == Layer::Mobys
        && renderer::render_opt::enabled(renderer::render_opt::Opt::MobyPoseInPlace)
        && rewrite_mobys(instances)) {
        stats::gauge("moby regroups", 0);
        return;
    }
    if (layer == Layer::Mobys) {
        stats::gauge("moby regroups", 1);
    }

    auto& groups = m_groups[static_cast<std::size_t>(layer)];
    auto& idle = m_idle[static_cast<std::size_t>(layer)];
    idle.insert(
        idle.end(), std::make_move_iterator(groups.begin()), std::make_move_iterator(groups.end())
    );
    groups.clear();
    // A static layer set again (choose_scenery) keeps its bounds and resident instances.
    if (scenery != nullptr) {
        build_scenery_groups(layer, static_cast<std::size_t>(scenery - m_scenery.data()));
    } else {
        build_groups(layer, instances, layer == Layer::Mobys);
    }

    // The moby groups as build_groups made them: where each instance went, for the next call.
    if (layer == Layer::Mobys) {
        remember_mobys(instances);
    }
}

void LevelScene::choose_scenery(
    float scale, const renderer::Vec3& eye, const renderer::Mat4& projection
) {
    // How much farther than its depth a point in the view can be: 1 / the cosine of the view's
    // corner, from the projection's tangents. Within it, a straight-line distance below this times
    // the draw distance holds every instance the game draws.
    const float tx = projection[0] != 0.0f ? 1.0f / projection[0] : 0.0f;
    const float ty = projection[5] != 0.0f ? 1.0f / projection[5] : 0.0f;
    const float reach = std::sqrt(1.0f + tx * tx + ty * ty);
    constexpr float kLeaveMargin = 8.0f;  // game units past its distance before one is left out
    bool rebuilt = false;
    for (std::size_t k = 0; k < m_scenery.size(); ++k) {
        Scenery& scenery = m_scenery[k];
        const Layer layer = kSceneryLayers[k];
        if (scenery.source.empty() || scenery.distances.empty()) {
            continue;
        }
        // Unlimited again after a distance: the instances as loaded, once.
        if (!(scale > 0.0f)) {
            if (layer == Layer::Shrubs && m_shrubs_hidden_in_place) {
                show_shrubs();
            }
            if (!scenery.drawn.empty()) {
                scenery.drawn.clear();
                set_scenery(k);
            }
            continue;
        }
        const bool first = scenery.drawn.empty();
        scenery.drawn.resize(scenery.source.size(), 1);
        bool changed = first;
        // The shrubs ShrubProc draws whole this tick, when it was replayed: the others fade or are
        // billboards (add_shrub_effects), or are not drawn.
        const bool replayed = layer == Layer::Shrubs && shrub_draws_usable();
        const std::size_t count = scenery.source.size();
        constexpr std::size_t kAhead = 16;
        if (replayed && backend_culls(layer)) {
            // Every shrub in its group, the ones not drawn whole hidden there (hide_shrub).
            scenery.due.clear();
            if (!m_shrubs_hidden_in_place || first) {
                std::fill(scenery.drawn.begin(), scenery.drawn.end(), std::uint8_t{1});
                m_shrubs_hidden_in_place = true;
                set_scenery(k);
                rebuilt = true;
            }
            if (m_shrub_places_stale) {
                place_shrubs();
            }
            const ShrubDraw* const draws = m_shrub_draws.data();
            const std::uint8_t* const hidden = m_shrub_hidden.data();
            for (std::size_t i = 0; i < count; ++i) {
                if (i + kAhead < count) {
                    prefetch(&draws[i + kAhead]);
                }
                const std::uint8_t hide = draws[i].mesh == 0x80 ? 0 : 1;
                if (hidden[i] != hide) {
                    hide_shrub(i, hide != 0);
                }
            }
            continue;
        }
        if (layer == Layer::Shrubs && m_shrubs_hidden_in_place) {
            show_shrubs();
        }
        if (replayed) {
            scenery.due.clear();
            const ShrubDraw* const draws = m_shrub_draws.data();
            for (std::size_t i = 0; i < count; ++i) {
                // A draw is some 70 bytes, of which one is read: asked for ahead
                // (common/prefetch.h).
                if (i + kAhead < count) {
                    prefetch(&draws[i + kAhead]);
                }
                const std::uint8_t drawn = draws[i].mesh == 0x80 ? 1 : 0;
                changed = changed || scenery.drawn[i] != drawn;
                scenery.drawn[i] = drawn;
            }
        } else {
            // A level's thousands of ties were each tested every frame, 0.4 ms of a frame on the
            // PS3 for Kerwan's 5,100. An answer can only be another once the eye has gone as far
            // as the instance was from its limit when it was tested: each keeps how far the eye
            // has to have travelled in all by then (Scenery::due), and is tested again only
            // then. The eye's path is no shorter than the change of any distance from it.
            const float gone_x = eye[0] - scenery.eye[0];
            const float gone_y = eye[1] - scenery.eye[1];
            const float gone_z = eye[2] - scenery.eye[2];
            scenery.travelled += std::sqrt(gone_x * gone_x + gone_y * gone_y + gone_z * gone_z);
            // All of them: the first time, with another scale or reach, and before the sum of
            // the path grows past what a float holds finely (or is no number).
            constexpr double kFarthest = 30000.0;
            const bool all = first || scenery.due.size() != count || scenery.scale != scale
                             || scenery.reach != reach || !(scenery.travelled < kFarthest);
            if (all) {
                scenery.travelled = 0.0;
                scenery.due.assign(count, 0);
            }
            scenery.eye = eye;
            scenery.scale = scale;
            scenery.reach = reach;
            const auto travelled = static_cast<float>(scenery.travelled);
            const std::uint32_t now = std::bit_cast<std::uint32_t>(travelled);
            const std::uint32_t* const due = scenery.due.data();
            for (std::size_t i = 0; i < count; ++i) {
                if ((i & 31) == 0 && i + 64 < count) {
                    prefetch(&due[i + 64]);
                }
                if (due[i] > now) {
                    continue;
                }
                const Vec3& centre = scenery.centres[i];
                const Vec3 to{centre[0] - eye[0], centre[1] - eye[1], centre[2] - eye[2]};
                const bool was = !first && scenery.drawn[i] != 0;
                // Squared, so that the test needs no root: limit and limit + margin, both
                // positive.
                const float limit = scenery.distances[i] * scale * reach;
                const float reach_to = was ? limit + kLeaveMargin : limit;
                const float away = to[0] * to[0] + to[1] * to[1] + to[2] * to[2];
                const bool shown = limit > 0.0f
                                   && (was ? away <= reach_to * reach_to : away < reach_to * reach_to);
                const std::uint8_t drawn = shown ? 1 : 0;
                changed = changed || scenery.drawn[i] != drawn;
                scenery.drawn[i] = drawn;
                // How far the eye may go before the next test's answer can be another: to the
                // limit it will be tested against (with the margin once it is shown), less what
                // the floats' rounding could come to, many times over. An instance without a
                // limit is never shown.
                float until = std::numeric_limits<float>::max();
                if (limit > 0.0f) {
                    const float distance = std::sqrt(away);
                    const float against = shown ? limit + kLeaveMargin : limit;
                    const float slack =
                        std::fabs(distance - against) - (1.0e-3f * (distance + against) + 0.05f);
                    until = slack > 0.0f ? travelled + slack : travelled;
                }
                scenery.due[i] = std::bit_cast<std::uint32_t>(until);
            }
        }
        if (!changed) {
            continue;
        }
        set_scenery(k);
        rebuilt = true;
    }
    // How often the layers are grouped again (a frame's average: the share of frames).
    if (stats::enabled()) {
        stats::gauge("scenery regroups", rebuilt ? 1 : 0);
    }
}

void LevelScene::place_shrubs() {
    const Scenery& scenery = m_scenery[1];
    const MovedScenery& moved = m_moved[1];
    auto& groups = m_groups[static_cast<std::size_t>(Layer::Shrubs)];
    // A group kept as it was has the flags it had: none stands, the caller hides again.
    std::map<std::uint32_t, std::uint32_t> group_of_key;
    for (std::size_t g = 0; g < groups.size(); ++g) {
        for (renderer::GpuCullBounds& bounds : groups[g].gpu_bounds) {
            bounds.flags &= ~renderer::GpuCullBounds::kHidden;
        }
        Instance of;
        of.model = groups[g].model;
        of.floats_on_water = groups[g].floats_on_water;
        of.gameplay_essential = groups[g].gameplay_essential;
        of.blend = groups[g].blend;
        of.hero_shadow_caster = groups[g].hero_shadow_caster;
        group_of_key.emplace(group_key(of), static_cast<std::uint32_t>(g));
    }
    m_backend_tests[static_cast<std::size_t>(Layer::Shrubs)].stale = true;
    m_shrub_places.assign(scenery.source.size(), {});
    m_shrub_hidden.assign(scenery.source.size(), 0);
    // The instances as resident_scenery lists them, each in its group at the place build_groups
    // gave it: the next of its key.
    std::vector<std::uint32_t> filled(groups.size(), 0);
    for (std::size_t i = 0; i < scenery.source.size(); ++i) {
        if ((!scenery.drawn.empty() && scenery.drawn[i] == 0)
            || (i < moved.state.size() && moved.state[i] != 0)) {
            continue;
        }
        const auto group = group_of_key.find(group_key(scenery.source[i]));
        if (group == group_of_key.end()) {
            continue;
        }
        const std::uint32_t slot = filled[group->second]++;
        if (slot < groups[group->second].gpu_bounds.size()) {
            m_shrub_places[i] = {group->second, slot};
        }
    }
    m_shrub_places_stale = false;
}

void LevelScene::hide_shrub(std::size_t i, bool hidden) {
    m_shrub_hidden[i] = hidden ? 1 : 0;
    const ShrubPlace place = m_shrub_places[i];
    auto& groups = m_groups[static_cast<std::size_t>(Layer::Shrubs)];
    if (place.group >= groups.size() || place.slot >= groups[place.group].gpu_bounds.size()) {
        return;
    }
    Group& group = groups[place.group];
    std::uint32_t& flags = group.gpu_bounds[place.slot].flags;
    flags = hidden ? flags | renderer::GpuCullBounds::kHidden
                   : flags & ~renderer::GpuCullBounds::kHidden;
    // What was worked out of the group's instances for a camera is of the ones shown before.
    group.camera_valid = false;
    group.pvs_valid = false;
    // The backend's test has its own row of the bounds, until the groups are built again.
    BackendTest& test = m_backend_tests[static_cast<std::size_t>(Layer::Shrubs)];
    if (!test.stale && place.group < test.first.size()
        && test.first[place.group] + place.slot < test.bounds.size()) {
        test.bounds[test.first[place.group] + place.slot].flags = flags;
        test.tested = false;
    }
}

void LevelScene::show_shrubs() {
    for (Group& group : m_groups[static_cast<std::size_t>(Layer::Shrubs)]) {
        for (renderer::GpuCullBounds& bounds : group.gpu_bounds) {
            bounds.flags &= ~renderer::GpuCullBounds::kHidden;
        }
        group.camera_valid = false;
        group.pvs_valid = false;
    }
    m_backend_tests[static_cast<std::size_t>(Layer::Shrubs)].stale = true;
    std::fill(m_shrub_hidden.begin(), m_shrub_hidden.end(), std::uint8_t{0});
    m_shrubs_hidden_in_place = false;
}

std::vector<Instance> LevelScene::resident_scenery(std::size_t k) const {
    const Scenery& scenery = m_scenery[k];
    const MovedScenery& moved = m_moved[k];
    std::vector<Instance> resident;
    resident.reserve(scenery.source.size());
    for (std::size_t i = 0; i < scenery.source.size(); ++i) {
        if ((!scenery.drawn.empty() && scenery.drawn[i] == 0)
            || (i < moved.state.size() && moved.state[i] != 0)) {
            continue;
        }
        resident.push_back(scenery.source[i]);
    }
    return resident;
}

void LevelScene::move_scenery(const GameScenery& game) {
    // The terrain's occlusion words from the game's records (GameScenery::terrain_occlusion), once
    // they differ from the primitives': the cached visible lists are made again.
    if (!game.terrain_occlusion.empty()) {
        // The streamed chunk the game's records are (Going Commando: the level's own terrain, or a
        // chunk it loaded in its place): the one with as many fragments. Only that one is drawn.
        std::map<int, std::size_t> fragments;
        for (const Model& model : m_models) {
            for (const Primitive& p : model.primitives) {
                if (p.terrain_fragment >= 0) {
                    auto& n = fragments[p.terrain_chunk];
                    n = std::max(n, static_cast<std::size_t>(p.terrain_fragment) + 1);
                }
            }
        }
        int chunk = -1;
        for (const auto& [c, n] : fragments) {
            if (n == game.terrain_occlusion.size() && chunk < 0) {
                chunk = c;
            }
        }
        bool changed = chunk != m_terrain_chunk;
        m_terrain_chunk = chunk;
        for (Model& model : m_models) {
            for (Primitive& p : model.primitives) {
                if (p.terrain_fragment >= 0 && p.terrain_chunk == chunk
                    && static_cast<std::size_t>(p.terrain_fragment)
                           < game.terrain_occlusion.size()) {
                    const std::uint16_t word =
                        game.terrain_occlusion[static_cast<std::size_t>(p.terrain_fragment)];
                    changed = changed || p.occlusion != word;
                    p.occlusion = word;
                }
            }
        }
        if (changed || game.terrain_far != m_terrain_far) {
            m_terrain_far = game.terrain_far;
            for (auto& cached : m_pvs_models) {
                cached.valid = false;
            }
        }
    }
    // How far a matrix entry may be from the loaded one and still be taken for it: the export
    // writes the game's floats, so only a move changes them.
    constexpr float kSame = 1.0e-3f;
    m_moved_count = 0;
    for (std::size_t k = 0; k < m_scenery.size(); ++k) {
        const Scenery& scenery = m_scenery[k];
        MovedScenery& moved = m_moved[k];
        const auto& now = game.matrices[k];
        const std::size_t count = scenery.source.size();
        if (count == 0 || now.size() != count) {
            continue;
        }
        // The first time: the game's matrices must be the loaded instances', or the layer is
        // drawn as loaded (an edited level, another export's order).
        if (moved.checked < 0) {
            std::size_t same = 0;
            for (std::size_t i = 0; i < count; ++i) {
                const Mat4& m = scenery.source[i].matrix;
                same += std::abs(now[i][9] - m[12]) < 0.01f && std::abs(now[i][10] - m[13]) < 0.01f
                        && std::abs(now[i][11] - m[14]) < 0.01f;
            }
            moved.checked = same * 10 >= count * 9 ? 1 : 0;
            if (moved.checked == 0) {
                log::warn(
                    "{}: {} of {} game matrices are the loaded instances'; drawn as loaded",
                    layer_name(kSceneryLayers[k]),
                    same,
                    count
                );
            }
            moved.state.assign(count, 0);
            moved.matrix.assign(count, renderer::identity());
            moved.lit.assign(count, renderer::identity());
            moved.lit_set.assign(count, 0xFF);
            moved.lit_points.assign(count, {});
        }
        if (moved.checked == 0) {
            continue;
        }
        const bool ties = kSceneryLayers[k] == Layer::Ties;
        const bool listed =
            ties && game.tie_lights.size() == count && game.tie_spheres.size() == count;
        // The ones the game hides by a bit of their record (GameScenery::tie_hidden): Dobbo
        // Orbit's buildings, whose ties stay where they stood once Giant Clank has knocked them
        // down, their collision mobys deleted.
        const auto& hidden = ties ? game.tie_hidden : game.shrub_hidden;
        bool changed = false;
        for (std::size_t i = 0; i < count; ++i) {
            const Mat4& m = scenery.source[i].matrix;
            const auto& g = now[i];
            bool zero = true, same = true;
            for (std::size_t c = 0; c < 4; ++c) {
                for (std::size_t r = 0; r < 3; ++r) {
                    const float v = g[c * 3 + r];
                    zero = zero && (c == 3 || v == 0.0f);
                    same = same && std::abs(v - m[c * 4 + r]) < kSame;
                }
            }
            const bool gone = hidden.size() == count && hidden[i] != 0;
            const std::uint8_t state = zero || gone ? 2 : same ? 0 : 1;
            m_moved_count += state == 1;
            changed = changed || state != moved.state[i];
            moved.state[i] = state;
            Mat4& w = moved.matrix[i];
            if (state == 1) {
                for (std::size_t c = 0; c < 4; ++c) {
                    for (std::size_t r = 0; r < 3; ++r) {
                        w[c * 4 + r] = g[c * 3 + r];
                    }
                    w[c * 4 + 3] = c == 3 ? 1.0f : 0.0f;
                }
            }
            // A shrub a point light reaches (its record's list) or the game moved is lit again by
            // LightShrubs' pass with its merged third light; one neither, as loaded.
            if (!ties && i < m_shrub_relight.size() && state != 2) {
                const bool shrub_listed =
                    game.shrub_lights.size() == count && game.shrub_spheres.size() == count;
                const std::uint16_t list = shrub_listed ? game.shrub_lights[i] : 0xFFFF;
                std::array<float, 32> key{};
                for (std::uint16_t l = list, n = 0; (l & 0xF) != 0xF && n < 4; l >>= 4, ++n) {
                    std::copy_n(m_point_lights.data() + 8 * (l & 7), 8, key.data() + 8 * n);
                }
                const std::uint8_t set = state == 1 || list != 0xFFFF ? 0 : 0xFF;
                const Mat4& where = state == 1 ? w : m;
                const std::array<float, 4> centre =
                    shrub_listed ? game.shrub_spheres[i] : std::array<float, 4>{};
                key[31] = static_cast<float>(list);
                if (moved.lit_set[i] == set
                    && (set == 0xFF || (moved.lit[i] == where && moved.lit_points[i] == key))) {
                    continue;
                }
                relight_shrub(i, set == 0xFF ? nullptr : &where, list, centre);
                moved.lit[i] = where;
                moved.lit_set[i] = set;
                moved.lit_points[i] = key;
                continue;
            }
            if (!ties || i >= m_tie_relight.size() || state == 2) {
                continue;
            }
            // A tie the game moved is lit again by where it is now, one a point light reaches
            // with it too; one neither moved nor reached, as loaded.
            std::array<TiePointLight, 4> points{};
            std::array<float, 32> key{};
            std::size_t lights = 0;
            for (std::uint16_t list = listed ? game.tie_lights[i] : 0xFFFF; lights < 4;
                 list >>= 4) {
                const std::size_t slot = list & 0xF;
                if (slot == 0xF) {
                    break;
                }
                TiePointLight& p = points[lights];
                const float* bank = m_point_lights.data() + 8 * (slot & 7);
                p.colour = {bank[0], bank[1], bank[2]};
                p.falloff = bank[3];
                p.position = {bank[4], bank[5], bank[6]};
                p.reach = bank[7];
                std::copy_n(bank, 8, key.data() + 8 * lights);
                ++lights;
            }
            const std::uint8_t set = state == 1 || lights > 0 ? m_tie_relight[i].light_set : 0xFF;
            const Mat4& where = state == 1 ? w : m;
            if (moved.lit_set[i] == set
                && (set == 0xFF || (moved.lit[i] == where && moved.lit_points[i] == key))) {
                continue;
            }
            if (set == 0xFF) {
                relight_moved_tie(i, nullptr);
            } else {
                relight_moved_tie(
                    i,
                    &where,
                    std::span<const TiePointLight>(points.data(), lights),
                    listed ? game.tie_spheres[i] : std::array<float, 4>{}
                );
            }
            moved.lit[i] = where;
            moved.lit_set[i] = set;
            moved.lit_points[i] = key;
        }
        if (changed) {
            set_scenery(k);
        }
    }
}

void LevelScene::relight_moved_tie(
    std::size_t i,
    const Mat4* matrix,
    std::span<const TiePointLight> points,
    const std::array<float, 4>& sphere
) {
    const Instance& instance = m_scenery[0].source[i];
    const TieRelight& relight = m_tie_relight[i];
    if (m_lights == 0 || instance.lights < 0 || relight.cls < 0
        || static_cast<std::size_t>(relight.cls) >= m_tie_relight_classes.size()
        || static_cast<std::size_t>(relight.first) + relight.count > m_tie_slots.size()) {
        return;
    }
    const TieRelightClass& cls = m_tie_relight_classes[static_cast<std::size_t>(relight.cls)];
    const std::size_t first = static_cast<std::size_t>(instance.lights);
    const std::size_t count = cls.vertices.size() / 5;
    if (first + count > m_light_colours.size()) {
        return;
    }
    std::vector<std::uint32_t> colours;
    if (matrix != nullptr && m_light_sets.size() == std::size_t{16} * 16) {
        relight_tie(
            cls,
            std::span(m_tie_slots).subspan(relight.first, relight.count),
            *matrix,
            std::span<const float, 16>(m_light_sets.data() + 16 * relight.light_set, 16),
            colours,
            points,
            sphere
        );
    } else {
        colours.assign(m_light_colours.begin() + first, m_light_colours.begin() + first + count);
    }
    upload_light_colours(first, colours);
}

void LevelScene::upload_light_colours(std::size_t first, std::span<const std::uint32_t> colours) {
    // The texture's rows of 1024 colours that the instance's run crosses.
    constexpr std::size_t width = kLightWidth;
    std::vector<std::uint32_t> texels(colours.size());
    std::transform(colours.begin(), colours.end(), texels.begin(), light_texel);
    glBindTexture(GL_TEXTURE_2D, m_lights);
    for (std::size_t at = 0; at < colours.size();) {
        const std::size_t texel = first + at;
        const std::size_t run = std::min(colours.size() - at, width - texel % width);
        glTexSubImage2D(
            GL_TEXTURE_2D,
            0,
            static_cast<GLint>(texel % width),
            static_cast<GLint>(texel / width),
            static_cast<GLsizei>(run),
            1,
            GL_RGBA,
            GL_UNSIGNED_BYTE,
            texels.data() + at
        );
        at += run;
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}

void LevelScene::relight_shrub(
    std::size_t i, const Mat4* matrix, std::uint16_t list, const std::array<float, 4>& centre
) {
    const Instance& instance = m_scenery[1].source[i];
    const LevelData::ShrubRelight& relight = m_shrub_relight[i];
    if (m_lights == 0 || instance.lights < 0 || relight.cls < 0
        || static_cast<std::size_t>(relight.cls) >= m_shrub_relight_classes.size()) {
        return;
    }
    const std::size_t first = static_cast<std::size_t>(instance.lights);
    if (first + 24 > m_light_colours.size()) {
        return;
    }
    std::array<std::uint32_t, 24> colours{};
    if (matrix != nullptr && m_light_sets.size() == std::size_t{16} * 16) {
        // Ratchet & Clank's LightShrubs, which Going Commando's (0x2E2C38) is instruction for
        // instruction, point lights merged from the run-time record's centre and list.
        namespace geo = openrac::assets::rac1;
        geo::ShrubClass cls;
        cls.normals.assign(
            m_shrub_relight_classes[static_cast<std::size_t>(relight.cls)].begin(),
            m_shrub_relight_classes[static_cast<std::size_t>(relight.cls)].end()
        );
        geo::ShrubInstance inst;
        for (std::size_t c = 0; c < 4; ++c) {
            for (std::size_t r = 0; r < 4; ++r) {
                inst.matrix[c][r] = (*matrix)[c * 4 + r];
            }
        }
        inst.matrix[3][3] = 0.01f;
        inst.colour = relight.colour;
        inst.dir_lights = relight.select;
        geo::LightBank bank;
        for (std::size_t s = 0; s < 16 && s < bank.sets.size(); ++s) {
            std::memcpy(&bank.sets[s], m_light_sets.data() + 16 * s, sizeof(geo::DirLightSet));
        }
        bank.count = 16;
        geo::PointLightBank points{};
        std::memcpy(points.data(), m_point_lights.data(), sizeof(points));
        const geo::ShrubPalette palette = geo::light_shrub_instance(
            cls, inst, bank, geo::ShrubPointLights{&points, list, &centre}
        );
        for (std::size_t j = 0; j < 24; ++j) {
            colours[j] = static_cast<std::uint32_t>(palette[j][0])
                         | static_cast<std::uint32_t>(palette[j][1]) << 8
                         | static_cast<std::uint32_t>(palette[j][2]) << 16
                         | static_cast<std::uint32_t>(palette[j][3]) << 24;
        }
    } else {
        std::copy_n(
            m_light_colours.begin() + static_cast<std::ptrdiff_t>(first), 24, colours.begin()
        );
    }
    upload_light_colours(first, colours);
}

void LevelScene::add_moved_scenery(
    std::vector<Instance>& live,
    const std::array<bool, 2>& layers,
    const std::function<Mat4(std::size_t, std::size_t, const Mat4&)>& at
) const {
    for (std::size_t k = 0; k < m_scenery.size(); ++k) {
        // A layer whose pass the game did not run this tick (the vendor's frozen world) has none.
        if (k >= layers.size() || !layers[k]) {
            continue;
        }
        const Scenery& scenery = m_scenery[k];
        const MovedScenery& moved = m_moved[k];
        for (std::size_t i = 0; i < moved.state.size() && i < scenery.source.size(); ++i) {
            if (moved.state[i] != 1 || (!scenery.drawn.empty() && scenery.drawn[i] == 0)) {
                continue;
            }
            Instance instance = scenery.source[i];
            instance.matrix = at ? at(k, i, moved.matrix[i]) : moved.matrix[i];
            instance.occlusion = Pvs::always;
            // A stable identity for the motion history: layer and place, apart from the mobys'
            // addresses (below 0x2000000).
            instance.temporal_id = (std::uint64_t{k + 1} << 40) | i;
            live.push_back(instance);
        }
    }
}

bool LevelScene::shrub_draws_usable() const {
    const Scenery& shrubs = m_scenery[1];
    return !shrubs.source.empty() && !shrubs.distances.empty()
           && m_shrub_draws.size() == shrubs.source.size()
           && m_shrub_billboards.size() == shrubs.source.size();
}

void LevelScene::set_shrub_draws(std::vector<ShrubDraw> draws) {
    m_shrub_draws = std::move(draws);
}

void LevelScene::add_shrub_effects(std::vector<Instance>& live) const {
    if (!shrub_draws_usable()) {
        return;
    }
    const auto& source = m_scenery[1].source;
    for (std::size_t i = 0; i < source.size(); ++i) {
        const ShrubDraw& draw = m_shrub_draws[i];
        // The fading list: the mesh at its vertex alpha, its texels at 0x0C and over writing depth.
        if (draw.mesh != 0 && draw.mesh < 0x80) {
            Instance mesh = source[i];
            mesh.tint[3] = static_cast<float>(draw.mesh) / 128.0f;
            mesh.blend = 4;
            live.push_back(mesh);
        }
        // The billboard: its first pass (0x80, TEST 0x5360b) as a moby's face, its second (TEST
        // 0x53001) blended without depth; coloured with the instance's average lit colour.
        if (draw.billboard != 0 && m_shrub_billboards[i] >= 0) {
            Instance billboard;
            billboard.model = static_cast<std::uint32_t>(m_shrub_billboards[i]);
            billboard.matrix = draw.billboard_matrix;
            billboard.tint = m_shrub_colours[i];
            billboard.tint[3] = static_cast<float>(draw.billboard) / 128.0f;
            billboard.blend = draw.billboard == 0x80 ? 1 : 5;
            billboard.occlusion = source[i].occlusion;
            live.push_back(billboard);
        }
    }
}

void LevelScene::remember_mobys(const std::vector<Instance>& instances) {
    auto& layout = m_moby_layout;
    const auto& groups = m_groups[static_cast<std::size_t>(Layer::Mobys)];
    layout.keys.resize(instances.size());
    layout.group.resize(instances.size());
    layout.slot.resize(instances.size());
    layout.spheres.resize(instances.size());
    layout.filled.assign(groups.size(), 0);
    layout.sphere_off = moby_sphere_culling_off();

    // Each instance's group, by its key (build_groups' lists are the groups, in order), and its
    // place in it, in the order build_groups appended it.
    for (std::size_t n = 0; n < instances.size(); ++n) {
        const std::uint32_t key = group_key(instances[n]);
        const std::size_t group = m_group_of_key.at(key);
        layout.keys[n] = key;
        layout.group[n] = static_cast<std::uint32_t>(group);
        layout.slot[n] = layout.filled[group]++;
        layout.spheres[n] = instances[n].world_sphere;
    }

    layout.valid = true;
}

bool LevelScene::rewrite_mobys(const std::vector<Instance>& instances) {
    auto& layout = m_moby_layout;
    auto& groups = m_groups[static_cast<std::size_t>(Layer::Mobys)];

    // No layout, one of another count of mobys, or bounds made with the sphere switch otherwise
    // (OPENRAC_MOBY_SPHERE_CULL_OFF changed since): they are grouped again.
    if (!layout.valid || instances.size() != layout.keys.size()
        || layout.filled.size() != groups.size()
        || layout.sphere_off != moby_sphere_culling_off()) {
        return false;
    }

    // A moby of another class, blend or shadow role at a place: the membership changed.
    for (std::size_t n = 0; n < instances.size(); ++n) {
        // Another key at this place: grouped again.
        if (group_key(instances[n]) != layout.keys[n]) {
            return false;
        }
    }

    const bool native_gpu_bounds = gl::is_vulkan() || backend_tests(Layer::Mobys);

    // Each moby's attributes into its place; its bounds again only when its pose or sphere moved.
    // A group none of whose mobys' attributes changed (crates, a level's standing machines) has
    // them in its buffer already.
    layout.changed.assign(groups.size(), 0);
    for (std::size_t n = 0; n < instances.size(); ++n) {
        Group& g = groups[layout.group[n]];
        const std::uint32_t slot = layout.slot[n];
        const InstanceData data = instance_data(instances[n]);
        const auto& sphere = instances[n].world_sphere;
        const bool attributes =
            std::memcmp(&g.cpu_instances[slot], &data, sizeof(data)) != 0;
        const bool moved =
            attributes
            || std::memcmp(layout.spheres[n].data(), sphere.data(), sizeof(sphere)) != 0;
        layout.changed[layout.group[n]] |= attributes ? 1 : 0;
        g.cpu_instances[slot] = data;
        g.overlay_instances = g.overlay_instances || data.moby_light[3] > 1.5f;
        if (g.floats_on_water) {
            g.floating_ids[slot] = instances[n].temporal_id;
        }
        g.occlusion[slot] = instances[n].occlusion;

        // The same pose and sphere give the same bounds as before.
        if (moved) {
            g.caster_bounds[slot] = instance_bounds(
                m_models[g.model], data, sphere, layout.sphere_off, g.floats_on_water
            );
            layout.spheres[n] = sphere;
            // The sphere those bounds are of, for build_groups.
            if (slot < g.built_spheres.size()) {
                g.built_spheres[slot] = sphere;
            }
        }

        // The GPU's form also carries the PVS word, which may change with the same pose.
        if (native_gpu_bounds && slot < g.gpu_bounds.size()) {
            g.gpu_bounds[slot] = gpu_cull_bounds(g.caster_bounds[slot], data, g.occlusion[slot]);
        }
    }

    // The backend's test is of the bounds as they are now.
    m_backend_tests[static_cast<std::size_t>(Layer::Mobys)].stale = true;
    // Each changed group's instances sent, and what build_groups derives from them made again.
    for (std::size_t index = 0; index < groups.size(); ++index) {
        Group& g = groups[index];
        if (layout.changed[index] != 0) {
            fill_group(g, g.cpu_instances, GL_STREAM_DRAW);
            g.shadow_solid_instances = solid_shadow_instances(g.cpu_instances);
        }
        g.camera_valid = false;
        g.pvs_valid = false;
    }

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    return true;
}

void LevelScene::set_palette(const std::vector<JointColumns>& matrices) {
    // The CPU time of the joint palette's upload, every frame the mobys move.
    const stats::Scope pass("moby palette");
    if (matrices.empty()) {
        return;
    }
    if (m_palette == 0) {
        glGenTextures(1, &m_palette);
        glBindTexture(GL_TEXTURE_2D, m_palette);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    }
    // Whole rows: the matrices, then zeros to the end of the last row.
    constexpr std::size_t kPerRow = kPaletteWidth / 4;
    const std::size_t rows = (matrices.size() + kPerRow - 1) / kPerRow;
    stats::gauge("moby palette rows", double(rows));

    // The texture holds these joints already, bit for bit (a still palette): nothing is sent.
    if (renderer::render_opt::enabled(renderer::render_opt::Opt::MobyPoseInPlace)
        && rows <= m_palette_rows && same_palette(matrices, m_palette_data, rows * kPerRow)) {
        stats::gauge("moby palette changed rows", 0);
        stats::gauge("moby palette uploaded rows", 0);
        stats::gauge("moby palette upload calls", 0);
        glBindTexture(GL_TEXTURE_2D, 0);
        return;
    }

    static const bool& full_upload =
        stats::probe("OPENRAC_VK_PALETTE_PARTIAL_OFF", "Upload complete Vulkan joint palettes");
    if (gl::is_vulkan() && renderer::render_opt::enabled(renderer::render_opt::Opt::MobyPoseInPlace)
        && rows <= m_palette_rows && m_palette_data.size() == rows * kPerRow) {
        std::array<JointColumns, kPerRow> last{};
        const auto tail = matrices.size() - (rows - 1) * kPerRow;
        std::copy_n(matrices.data() + (rows - 1) * kPerRow, tail, last.data());
        std::array<std::pair<std::size_t, std::size_t>, 8> runs{};
        std::size_t run_count = 0;
        std::size_t changed_rows = 0;
        for (std::size_t row = 0; row < rows; ++row) {
            const auto* source = row + 1 == rows ? last.data() : matrices.data() + row * kPerRow;
            auto* previous = m_palette_data.data() + row * kPerRow;
            if (std::memcmp(source, previous, sizeof(last)) == 0) {
                continue;
            }
            std::copy_n(source, kPerRow, previous);
            ++changed_rows;
            if (run_count <= runs.size()) {
                if (run_count != 0 && runs[run_count - 1].second == row) {
                    runs[run_count - 1].second = row + 1;
                } else if (run_count < runs.size()) {
                    runs[run_count++] = {row, row + 1};
                } else {
                    ++run_count;
                }
            }
        }
        stats::gauge("moby palette changed rows", double(changed_rows));
        // Limit transfer calls when dirty rows are scattered or cover most of the palette.
        const bool sparse = !full_upload && run_count <= runs.size() && changed_rows <= rows / 2;
        glBindTexture(GL_TEXTURE_2D, m_palette);
        const auto upload_rows = [&](std::size_t first, std::size_t end) {
            glTexSubImage2D(
                GL_TEXTURE_2D,
                0,
                0,
                static_cast<GLint>(first),
                kPaletteWidth,
                static_cast<GLsizei>(end - first),
                GL_RGBA,
                GL_FLOAT,
                m_palette_data.data() + first * kPerRow
            );
        };
        if (sparse) {
            for (const auto& [first, end] : std::span(runs).first(run_count)) {
                upload_rows(first, end);
            }
        } else {
            upload_rows(0, rows);
        }
        stats::gauge("moby palette uploaded rows", double(sparse ? changed_rows : rows));
        stats::gauge("moby palette upload calls", double(sparse ? run_count : 1));
        glBindTexture(GL_TEXTURE_2D, 0);
        return;
    }

    stats::gauge("moby palette changed rows", double(rows));
    stats::gauge("moby palette uploaded rows", double(rows));
    stats::gauge("moby palette upload calls", 1);
    m_palette_data.assign(rows * kPerRow, JointColumns{});
    std::copy(matrices.begin(), matrices.end(), m_palette_data.begin());
    glBindTexture(GL_TEXTURE_2D, m_palette);
    // The texture keeps its storage while the palettes fit in it: only its texels are sent.
    if (rows > m_palette_rows) {
        glTexImage2D(
            GL_TEXTURE_2D,
            0,
            static_cast<GLint>(kRgba32f),
            kPaletteWidth,
            static_cast<GLsizei>(rows),
            0,
            GL_RGBA,
            GL_FLOAT,
            m_palette_data.data()
        );
        m_palette_rows = rows;
    } else {
        glTexSubImage2D(
            GL_TEXTURE_2D,
            0,
            0,
            0,
            kPaletteWidth,
            static_cast<GLsizei>(rows),
            GL_RGBA,
            GL_FLOAT,
            m_palette_data.data()
        );
    }
    glBindTexture(GL_TEXTURE_2D, 0);
}
}  // namespace openrac::scene
