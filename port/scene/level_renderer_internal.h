// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
// Private renderer utilities shared by scene uploads, instances, lighting and shadows.
#pragma once
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "renderer/gl/framebuffer.h"
#include "renderer/gl/gl.h"
#include "renderer/math.h"
#include "renderer/settings/render_opt.h"
#include "scene/level.h"
#if defined(OPENRAC_VULKAN)
#include "renderer/vulkan/vkgl.h"
#endif
namespace openrac::scene::render_detail {
inline bool gpu_driven() {
#if defined(OPENRAC_VULKAN)
    return vkgl::gpu_driven_active();
#else
    return false;
#endif
}

// Whether the backend leaves out a layer's instances the camera does not see by itself, as it
// writes their draws (glCullInstancesOPENRAC, gl.h): the ties and the shrubs, whose groups keep
// their instances and bounds from one frame to the next.
inline bool backend_culls(Layer layer) {
    return gl::glCullInstancesOPENRAC != nullptr && (layer == Layer::Ties || layer == Layer::Shrubs);
}

// Whether the backend makes the test of which of a layer's instances the camera sees
// (glTestInstancesOPENRAC): those layers, whose draws it also keeps, and the live mobys, which
// are drawn an instance at a time by the test's bytes. Their lists of the instances seen, made
// here and sent as buffers of their own, were 0.6 ms of every frame on the PS3 (Kerwan).
inline bool backend_tests(Layer layer) {
    return backend_culls(layer)
           || (gl::glCullInstancesOPENRAC != nullptr && layer == Layer::Mobys);
}

// The joint palette texture: RGBA32F, four texels (columns) per matrix, this many texels a row.
inline constexpr int kPaletteWidth = 1024;
inline constexpr gl::GLenum kRgba32f = 0x8814;
inline constexpr gl::GLenum kPaletteUnit = 1;
// The ties' lit colours: RGBA8, one texel per colour, this many a row.
inline constexpr int kLightWidth = 1024;
inline constexpr gl::GLenum kLightUnit = 2;

// A lit colour's word (red in its low byte) as the word whose bytes in memory are the texel's,
// red first, for an upload as GL_RGBA bytes: itself where the low byte is first in memory, its
// bytes turned round on the PlayStation 3.
inline std::uint32_t light_texel(std::uint32_t colour) {
    if constexpr (std::endian::native == std::endian::big) {
        return colour >> 24 | (colour >> 8 & 0xFF00u) | (colour << 8 & 0xFF0000u) | colour << 24;
    }
    return colour;
}

inline const void* offset(std::size_t bytes) {
    return reinterpret_cast<const void*>(bytes);
}

// Lets `target` and its GL objects go: a FrameBuffer frees them only in release() (its destructor
// runs where the context may be gone), so a reset alone would keep them on the GPU.
inline void release_target(std::unique_ptr<renderer::FrameBuffer>& target) {
    // Nothing made yet.
    if (!target) {
        return;
    }

    target->release();
    target.reset();
}

// Makes `target` a square map of `size` for the sun's and the hero's shadows (the atlas and its
// static caches): depth alone (shadow-depth-only), or, as before it, a colour with a depth-stencil
// texture. Each one that is copied into another must be made the same way, for the same format.
inline bool create_shadow_target(renderer::FrameBuffer& target, int size, std::string& error) {
    return renderer::render_opt::enabled(renderer::render_opt::Opt::ShadowDepthOnly)
               ? target.create_depth(size, size, error)
               : target.create(size, size, error, 1, true);
}

// The sides of what a camera sees (its view and projection, column-major), as planes a point is
// inside of when a x + b y + c z + d >= 0: left, right, bottom, top. Near and far are left out, so
// that nothing depends on the projection's depth range; they would leave out little.
inline std::array<std::array<float, 4>, 4> frustum_sides(const renderer::Mat4& m) {
    const auto row = [&](int i) {
        return std::array<float, 4>{m[i], m[4 + i], m[8 + i], m[12 + i]};
    };
    const auto x = row(0), y = row(1), w = row(3);
    std::array<std::array<float, 4>, 4> planes{};
    for (int k = 0; k < 4; ++k) {
        planes[0][k] = w[k] + x[k];
        planes[1][k] = w[k] - x[k];
        planes[2][k] = w[k] + y[k];
        planes[3][k] = w[k] - y[k];
    }
    return planes;
}

// Whether a box is wholly outside one of the sides: its corner furthest along the side's inward
// direction is outside it.
template <std::size_t N>
bool outside(
    const std::array<std::array<float, 4>, N>& planes,
    const renderer::Vec3& low,
    const renderer::Vec3& high,
    std::size_t plane_count = N
) {
    for (std::size_t i = 0; i < plane_count; ++i) {
        const auto& p = planes[i];
        const float x = p[0] >= 0.0f ? high[0] : low[0];
        const float y = p[1] >= 0.0f ? high[1] : low[1];
        const float z = p[2] >= 0.0f ? high[2] : low[2];
        if (p[0] * x + p[1] * y + p[2] * z + p[3] < 0.0f) {
            return true;
        }
    }
    return false;
}

}  // namespace openrac::scene::render_detail
