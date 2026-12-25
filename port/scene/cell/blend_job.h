// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// A palette blend as a job for the scene's SPU (program.cpp runs it, worker.h is the frame's
// side): two index images through one palette of 256 colours, a texel's colour the weighted sum
// trunc(colour[a[k]] * (1 - t) + colour[b[k]] * t) in each of R, G, B and A, the low byte kept
// (openrac_game_palette_blend, game_host.h; rac1's liquid texture). The SPU writes the texels to
// the job's room, the console's bytes in their order.
//
// Read by both processors' compilers: numbers of one size on both, addresses as 32 bits.

#pragma once

#include <cstdint>

namespace openrac::scene::cell {

// The most texels a job blends (rac1's liquid texture is 64 by 64).
inline constexpr std::uint32_t kBlendTexels = 4096;

struct alignas(16) BlendJob {
    std::uint32_t ram = 0;  // game memory: where its first byte is, and its size
    std::uint32_t ram_size = 0;
    std::uint32_t indices_a = 0;  // game addresses: `count` indices each, and 256 colours of 4 bytes
    std::uint32_t palette = 0;
    std::uint32_t indices_b = 0;
    std::uint32_t count = 0;    // texels, at most kBlendTexels
    std::uint32_t t_bits = 0;   // the weight of b, a float's bits
    std::uint32_t texels = 0;   // main-memory room for `count` texels of 4 bytes
};

}  // namespace openrac::scene::cell
