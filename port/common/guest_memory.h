// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Reading and writing game memory through a span of it, for code that is handed the memory and
// does not link the runtime (the window's readers, their tests). The span starts at a game address
// that is a multiple of 16 (main RAM starts at 0), and an offset into it is a game address less
// that start.
//
// On a little-endian host the span holds the console's bytes in a row. On a big-endian host game
// memory is mirrored (runtime/include/openrac/guest.h, GREF): each 16 bytes are kept in reverse, so
// that a number lies in the host's own order and no read swaps. The byte of offset A is at A ^ 15
// there, and a number of S bytes at (A ^ 15) - (S - 1) wherever it does not cross a 16-byte
// boundary. So nothing here hands out a pointer into the span: a number is read or written, and
// bytes are copied out or in, in the console's order.

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>

#include "common/byte_order.h"

namespace openrac::guest_memory {

// Whether game memory is mirrored on this host.
inline constexpr bool kMirrored = !byte_order::kHostIsLittleEndian;

// Where the byte of offset `offset` is in a span of game memory.
constexpr std::size_t byte_place(std::size_t offset) {
    return kMirrored ? offset ^ 15u : offset;
}

// Whether a number of `size` bytes at `offset` lies in one piece, in the host's order.
constexpr bool in_one_piece(std::size_t offset, std::size_t size) {
    return !kMirrored || (offset & 15u) + size <= 16;
}

// `size` bytes from `offset` on, in the console's order, to `to`.
inline void read_bytes(
    void* to, std::span<const std::uint8_t> memory, std::size_t offset, std::size_t size
) {
    if constexpr (!kMirrored) {
        std::memcpy(to, memory.data() + offset, size);
    } else {
        auto* out = static_cast<std::uint8_t*>(to);
        std::size_t i = 0;
        // Up to a row's start a byte at a time, then whole rows: a row's sixteen bytes lie in
        // the memory in reverse, eight at a time turned round. (A display list of 100 KB is read
        // so each tick; a byte at a time it took a millisecond on the PS3.)
        for (; i < size && ((offset + i) & 15u) != 0; ++i) {
            out[i] = memory[(offset + i) ^ 15u];
        }
        for (; i + 16 <= size; i += 16) {
            std::uint64_t first, second;
            std::memcpy(&first, memory.data() + offset + i + 8, 8);
            std::memcpy(&second, memory.data() + offset + i, 8);
            first = byte_order::byte_swapped(first);
            second = byte_order::byte_swapped(second);
            std::memcpy(out + i, &first, 8);
            std::memcpy(out + i + 8, &second, 8);
        }
        for (; i < size; ++i) {
            out[i] = memory[(offset + i) ^ 15u];
        }
    }
}

// `size` bytes in the console's order from `from` into the span from `offset` on.
inline void write_bytes(
    std::span<std::uint8_t> memory, std::size_t offset, const void* from, std::size_t size
) {
    if constexpr (!kMirrored) {
        std::memcpy(memory.data() + offset, from, size);
    } else {
        const auto* in = static_cast<const std::uint8_t*>(from);
        for (std::size_t i = 0; i < size; ++i) {
            memory[(offset + i) ^ 15u] = in[i];
        }
    }
}

// The number of type T at `offset` (a number, or an enumeration), in the host's order.
template <typename T>
T read(std::span<const std::uint8_t> memory, std::size_t offset) {
    static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>);
    T value;
    if (in_one_piece(offset, sizeof(T))) {
        const std::size_t at = kMirrored ? (offset ^ 15u) - (sizeof(T) - 1) : offset;
        std::memcpy(&value, memory.data() + at, sizeof value);
        return value;
    }
    read_bytes(&value, memory, offset, sizeof value);
    return byte_order::from_little_endian(value);
}

// A number of type T written at `offset`.
// A number at `offset` from `memory`, where the caller knows that it lies in the memory and, as
// every number aligned to its size does, whole in one of the 16 bytes: no test of either. For a
// loop over many records (a level's mobys each tick).
template <typename T>
T read_placed(const std::uint8_t* memory, std::size_t offset) {
    static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>);
    T value;
    std::memcpy(
        &value, memory + (kMirrored ? (offset ^ 15u) - (sizeof(T) - 1) : offset), sizeof value
    );
    return value;
}

template <typename T>
void write(std::span<std::uint8_t> memory, std::size_t offset, T value) {
    static_assert(std::is_arithmetic_v<T> || std::is_enum_v<T>);
    if (in_one_piece(offset, sizeof(T))) {
        const std::size_t at = kMirrored ? (offset ^ 15u) - (sizeof(T) - 1) : offset;
        std::memcpy(memory.data() + at, &value, sizeof value);
        return;
    }
    value = byte_order::from_little_endian(value);
    write_bytes(memory, offset, &value, sizeof value);
}

// COUNT numbers of type T from `offset` on into TO, each in the host's order.
template <typename T>
void read_numbers(
    T* to, std::span<const std::uint8_t> memory, std::size_t offset, std::size_t count
) {
    for (std::size_t i = 0; i < count; ++i) {
        to[i] = read<T>(memory, offset + i * sizeof(T));
    }
}

// The record of type T at `offset` (an aggregate of numbers and arrays, common/byte_order.h), each
// of its numbers in the host's order.
template <typename T>
T read_record(std::span<const std::uint8_t> memory, std::size_t offset) {
    T value;
    read_bytes(&value, memory, offset, sizeof value);
    return byte_order::from_little_endian(value);
}

}  // namespace openrac::guest_memory
