// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The hash of an image transfer's bytes, taken where a display list is walked off the render
// thread (the PS3's list SPU, scene/cell/list_program.cpp, which copies those bytes anyway). The
// 2D layer's pages come again with every list, and a menu sends the frame it opened over with
// every list too (500 KB to 1 MB); the texture pool tells a transfer it holds by comparing the
// bytes, which on the PS3 is a read of both copies from memory: 0.1 ms of the render thread a
// tick in play, and 1.3 to 2.7 ms in a menu with the copy and the hash a transfer into the frame
// took besides. A transfer that comes with its hash is told by the hash, and its bytes are not
// read.
//
// The hash is 128 bits in four words. A block of 16 bytes is four words, each with its first byte
// highest; a block is taken by
//
//     h[i] = (h[i] ^ block[i]) * kImageHashBy[i]        for each word
//     h[2] ^= rotl(h[0], 15);  h[3] ^= rotl(h[1], 15)
//     (h[0], h[1], h[2], h[3]) = (h[1], h[2], h[3], h[0])
//
// every step of which can be undone, so two runs of blocks that differ in one block never hash the
// same, and the words mix into each other from block to block. The bytes are taken in blocks, the
// last one filled with zeros, then a block of the byte count in its first word, then two of zeros.
// This file is the hash as plain arithmetic, for a processor that has the bytes anyway and for
// checking the SPU's; it has no includes of the port's, so the SPU's compiler reads it too.

#pragma once

#include <cstddef>
#include <cstdint>

namespace openrac::renderer {

inline constexpr std::uint32_t kImageHashStart[4] = {
    0x243F6A88u, 0x85A308D3u, 0x13198A2Eu, 0x03707344u
};
inline constexpr std::uint32_t kImageHashBy[4] = {
    0x9E3779B1u, 0x85EBCA77u, 0xC2B2AE3Du, 0x27D4EB2Fu
};

// An image transfer of the 2D path that came with its hash: where its first byte lies in the
// path, how many bytes it is, and the hash.
struct ImageHash {
    std::uint64_t at = 0;
    std::uint32_t bytes = 0;
    std::uint32_t words[4] = {};
};

// One block of 16 bytes into `h`.
inline void image_hash_block(std::uint32_t h[4], const std::uint8_t* block) {
    for (int i = 0; i < 4; ++i) {
        const std::uint32_t word = static_cast<std::uint32_t>(block[4 * i]) << 24
                                   | static_cast<std::uint32_t>(block[4 * i + 1]) << 16
                                   | static_cast<std::uint32_t>(block[4 * i + 2]) << 8
                                   | static_cast<std::uint32_t>(block[4 * i + 3]);
        h[i] = (h[i] ^ word) * kImageHashBy[i];
    }
    h[2] ^= h[0] << 15 | h[0] >> 17;
    h[3] ^= h[1] << 15 | h[1] >> 17;
    const std::uint32_t first = h[0];
    h[0] = h[1];
    h[1] = h[2];
    h[2] = h[3];
    h[3] = first;
}

// The hash of `size` bytes at `data`.
inline void image_hash(const std::uint8_t* data, std::size_t size, std::uint32_t h[4]) {
    for (int i = 0; i < 4; ++i) {
        h[i] = kImageHashStart[i];
    }
    std::size_t at = 0;
    for (; at + 16 <= size; at += 16) {
        image_hash_block(h, data + at);
    }
    std::uint8_t block[16] = {};
    if (at != size) {
        for (std::size_t i = 0; at + i < size; ++i) {
            block[i] = data[at + i];
        }
        image_hash_block(h, block);
    }
    const std::uint8_t count[16] = {
        static_cast<std::uint8_t>(size >> 24), static_cast<std::uint8_t>(size >> 16),
        static_cast<std::uint8_t>(size >> 8), static_cast<std::uint8_t>(size)
    };
    image_hash_block(h, count);
    const std::uint8_t zeros[16] = {};
    image_hash_block(h, zeros);
    image_hash_block(h, zeros);
}

}  // namespace openrac::renderer
