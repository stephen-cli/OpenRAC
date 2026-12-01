// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Game memory through a span of it (common/guest_memory.h): a number written is the number read,
// at an aligned offset and across a 16-byte boundary; the console's bytes copied in read as the
// little-endian number they spell, and a number written comes out as its little-endian bytes;
// numbers in a row and a record agree with the same numbers read one at a time. All of it holds
// whether the host keeps the memory in a row or mirrored.

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

#include "common/guest_memory.h"
#include "tests/check.h"

using namespace openrac::guest_memory;

namespace {

// A record of the readers' shape: numbers of each size, bytes and floats.
struct Record {
    std::uint32_t word = 0;
    std::int16_t half = 0;
    std::array<std::uint8_t, 2> bytes{};
    std::array<float, 2> floats{};
    std::uint64_t wide = 0;
};

static_assert(sizeof(Record) == 24);

constexpr std::size_t kSize = 0x100;

// Game memory holding bytes no test writes (0xA5), to tell a write that went astray.
std::vector<std::uint8_t> memory() {
    return std::vector<std::uint8_t>(kSize, 0xA5);
}

// The bytes of `ram` from `offset` on, in the console's order.
template <std::size_t N>
std::array<std::uint8_t, N> bytes_at(const std::vector<std::uint8_t>& ram, std::size_t offset) {
    std::array<std::uint8_t, N> bytes{};
    read_bytes(bytes.data(), ram, offset, N);
    return bytes;
}

// `value` written at `offset` is read back, as its little-endian bytes too, and nothing beside it
// is written.
template <typename T>
void round_trip(std::size_t offset, T value) {
    auto ram = memory();
    write<T>(ram, offset, value);
    CHECK(read<T>(ram, offset) == value);
    const auto bytes = bytes_at<sizeof(T)>(ram, offset);
    using Bits = std::make_unsigned_t<T>;
    for (std::size_t i = 0; i < sizeof(T); ++i) {
        CHECK(bytes[i] == static_cast<std::uint8_t>(static_cast<Bits>(value) >> (8 * i)));
    }
    CHECK(read<std::uint8_t>(ram, offset - 1) == 0xA5);
    CHECK(read<std::uint8_t>(ram, offset + sizeof(T)) == 0xA5);
}

void numbers() {
    // Aligned to their size, in the first, a middle and the last place of a 16-byte block.
    for (const std::size_t block : {std::size_t{0x10}, std::size_t{0x40}}) {
        for (const std::size_t in_block : {std::size_t{0}, std::size_t{8}}) {
            const std::size_t at = block + in_block;
            round_trip<std::uint8_t>(at, 0x81);
            round_trip<std::uint16_t>(at, 0x8123);
            round_trip<std::uint32_t>(at, 0x81234567u);
            round_trip<std::uint64_t>(at, 0x8123456789ABCDEFull);
            round_trip<std::int16_t>(at, -2);
            round_trip<std::int32_t>(at, -0x12345678);
        }
        round_trip<std::uint8_t>(block + 15, 0x7E);
        round_trip<std::uint16_t>(block + 14, 0xBEEF);
        round_trip<std::uint32_t>(block + 12, 0xDEADBEEFu);
    }
    // Unaligned within one block.
    round_trip<std::uint16_t>(0x21, 0x1234);
    round_trip<std::uint32_t>(0x23, 0x12345678u);
    round_trip<std::uint64_t>(0x25, 0x1122334455667788ull);
    // Across a 16-byte boundary, at every split.
    round_trip<std::uint16_t>(0x2F, 0xA1B2);
    for (std::size_t first = 1; first < 4; ++first) {
        round_trip<std::uint32_t>(0x30 - first, 0xA1B2C3D4u);
    }
    for (std::size_t first = 1; first < 8; ++first) {
        round_trip<std::uint64_t>(0x30 - first, 0xA1B2C3D4E5F60718ull);
    }
    // A float is its bits.
    auto ram = memory();
    write(ram, 0x40, 1.0f);
    CHECK(read<float>(ram, 0x40) == 1.0f);
    CHECK(read<std::uint32_t>(ram, 0x40) == 0x3F800000u);
    write(ram, 0x4E, -2.5f);  // across the boundary
    CHECK(read<float>(ram, 0x4E) == -2.5f);
    CHECK(read<std::uint32_t>(ram, 0x4E) == 0xC0200000u);
}

void console_bytes() {
    constexpr std::array<std::uint8_t, 8> kBytes{0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
    // Within a block (0x20), unaligned (0x33) and across a boundary (0x4D).
    for (const std::size_t at : {std::size_t{0x20}, std::size_t{0x33}, std::size_t{0x4D}}) {
        auto ram = memory();
        write_bytes(ram, at, kBytes.data(), kBytes.size());
        CHECK(read<std::uint8_t>(ram, at) == 0x01);
        CHECK(read<std::uint8_t>(ram, at + 7) == 0xEF);
        CHECK(read<std::uint16_t>(ram, at) == 0x2301);
        CHECK(read<std::uint32_t>(ram, at) == 0x67452301u);
        CHECK(read<std::uint32_t>(ram, at + 4) == 0xEFCDAB89u);
        CHECK(read<std::uint64_t>(ram, at) == 0xEFCDAB8967452301ull);
        CHECK(bytes_at<8>(ram, at) == kBytes);
        CHECK(read<std::uint8_t>(ram, at - 1) == 0xA5 && read<std::uint8_t>(ram, at + 8) == 0xA5);

        // The reverse: a number written is its little-endian bytes.
        ram = memory();
        write<std::uint32_t>(ram, at, 0x67452301u);
        write<std::uint32_t>(ram, at + 4, 0xEFCDAB89u);
        CHECK(bytes_at<8>(ram, at) == kBytes);
    }
    // Bytes over several blocks, from an odd offset: each where its offset says.
    auto ram = memory();
    std::array<std::uint8_t, 40> run{};
    for (std::size_t i = 0; i < run.size(); ++i) {
        run[i] = static_cast<std::uint8_t>(i + 1);
    }
    write_bytes(ram, 0x27, run.data(), run.size());
    for (std::size_t i = 0; i < run.size(); ++i) {
        CHECK(read<std::uint8_t>(ram, 0x27 + i) == run[i]);
    }
    CHECK(bytes_at<40>(ram, 0x27) == run);
    // Where a byte is: in a row on a little-endian host, the block reversed on a big-endian one.
    CHECK(ram[byte_place(0x27)] == 1);
    CHECK(byte_place(0x27) == (kMirrored ? 0x28u : 0x27u));
    CHECK(in_one_piece(0x2C, 4) && in_one_piece(0x28, 8));
    CHECK(in_one_piece(0x2D, 4) == !kMirrored);
}

void rows_and_records() {
    auto ram = memory();
    // Floats in a row from an offset that puts the fourth across a boundary.
    constexpr std::array<float, 6> kFloats{1.0f, -2.0f, 3.5f, 1024.0f, 0.125f, -0.0f};
    constexpr std::size_t kRow = 0x42;
    for (std::size_t i = 0; i < kFloats.size(); ++i) {
        write(ram, kRow + 4 * i, kFloats[i]);
    }
    std::array<float, 6> floats{};
    read_numbers(floats.data(), ram, kRow, floats.size());
    for (std::size_t i = 0; i < floats.size(); ++i) {
        CHECK(read<std::uint32_t>(ram, kRow + 4 * i) == std::bit_cast<std::uint32_t>(floats[i]));
        CHECK(std::bit_cast<std::uint32_t>(floats[i]) == std::bit_cast<std::uint32_t>(kFloats[i]));
    }
    std::array<std::uint16_t, 7> halves{};  // the seventh across the boundary
    read_numbers(halves.data(), ram, kRow + 1, halves.size());
    for (std::size_t i = 0; i < halves.size(); ++i) {
        CHECK(halves[i] == read<std::uint16_t>(ram, kRow + 1 + 2 * i));
    }

    // A record whose fields lie on both sides of a boundary (0x88 to 0xA0).
    constexpr std::size_t kRecord = 0x88;
    write<std::uint32_t>(ram, kRecord + offsetof(Record, word), 0x11223344u);
    write<std::int16_t>(ram, kRecord + offsetof(Record, half), -3);
    write<std::uint8_t>(ram, kRecord + offsetof(Record, bytes), 0xAA);
    write<std::uint8_t>(ram, kRecord + offsetof(Record, bytes) + 1, 0xBB);
    write(ram, kRecord + offsetof(Record, floats), 1.5f);
    write(ram, kRecord + offsetof(Record, floats) + 4, -8.0f);
    write<std::uint64_t>(ram, kRecord + offsetof(Record, wide), 0x0102030405060708ull);
    const auto record = read_record<Record>(ram, kRecord);
    CHECK(record.word == read<std::uint32_t>(ram, kRecord + offsetof(Record, word)));
    CHECK(record.word == 0x11223344u);
    CHECK(record.half == read<std::int16_t>(ram, kRecord + offsetof(Record, half)));
    CHECK(record.half == -3);
    CHECK(record.bytes[0] == 0xAA && record.bytes[1] == 0xBB);
    CHECK(record.floats[0] == read<float>(ram, kRecord + offsetof(Record, floats)));
    CHECK(record.floats[0] == 1.5f && record.floats[1] == -8.0f);
    CHECK(record.wide == read<std::uint64_t>(ram, kRecord + offsetof(Record, wide)));
    CHECK(record.wide == 0x0102030405060708ull);
}

}  // namespace

int main() {
    numbers();
    console_bytes();
    rows_and_records();
    return openrac::test::result();
}
