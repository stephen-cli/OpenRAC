// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#pragma once

// The baked level files' numbers (docs/port/BAKED_LEVELS.md): written and read a field at a time,
// each in its stated width and big-endian whatever the host, so that a file is the same bytes
// from any system that makes it (the game on the console, a build tool on a PC). A text is its
// length in bytes (u32) and the bytes; a list is its count (u32) and its items.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace openrac::scene::bake_wire {

// No text of a baked file is longer; a longer one read is not one.
inline constexpr std::uint32_t kLongestText = 4096;

// Whether this host's numbers lie as the files' do: a run of them is then read and written whole.
inline constexpr bool kHostOrder = std::endian::native == std::endian::big;

class Out {
public:
    explicit Out(std::FILE* file) : m_file(file) { m_buffer.reserve(kRoom); }
    ~Out() { flush(); }
    Out(const Out&) = delete;
    Out& operator=(const Out&) = delete;

    // Whether everything so far reached the file.
    bool ok() {
        flush();
        return m_ok;
    }

    // The bytes written so far.
    std::uint64_t at() const { return m_at; }

    void bytes(const void* from, std::size_t count) {
        if (count >= kRoom) {
            flush();
            m_ok = m_ok && std::fwrite(from, 1, count, m_file) == count;
        } else {
            if (m_buffer.size() + count > kRoom) {
                flush();
            }
            const auto* b = static_cast<const std::uint8_t*>(from);
            m_buffer.insert(m_buffer.end(), b, b + count);
        }
        m_at += count;
    }

    void u8(std::uint8_t v) { bytes(&v, 1); }

    void u16(std::uint16_t v) {
        const std::uint8_t b[2] = {static_cast<std::uint8_t>(v >> 8), static_cast<std::uint8_t>(v)};
        bytes(b, 2);
    }

    void u32(std::uint32_t v) {
        const std::uint8_t b[4] = {
            static_cast<std::uint8_t>(v >> 24),
            static_cast<std::uint8_t>(v >> 16),
            static_cast<std::uint8_t>(v >> 8),
            static_cast<std::uint8_t>(v),
        };
        bytes(b, 4);
    }

    void u64(std::uint64_t v) {
        u32(static_cast<std::uint32_t>(v >> 32));
        u32(static_cast<std::uint32_t>(v));
    }

    void i16(std::int16_t v) { u16(static_cast<std::uint16_t>(v)); }
    void i32(std::int32_t v) { u32(static_cast<std::uint32_t>(v)); }
    void f32(float v) { u32(std::bit_cast<std::uint32_t>(v)); }

    void text(const std::string& s) {
        u32(static_cast<std::uint32_t>(s.size()));
        bytes(s.data(), s.size());
    }

    // A list of floats or of 32-bit numbers: whole where the host's order is the files'.
    template <typename T>
    void words(const std::vector<T>& v) {
        static_assert(sizeof(T) == 4);
        u32(static_cast<std::uint32_t>(v.size()));
        if (kHostOrder) {
            bytes(v.data(), v.size() * 4);
            return;
        }
        for (const T& word : v) {
            u32(std::bit_cast<std::uint32_t>(word));
        }
    }

private:
    static constexpr std::size_t kRoom = 64 * 1024;

    void flush() {
        if (!m_buffer.empty()) {
            m_ok = m_ok && std::fwrite(m_buffer.data(), 1, m_buffer.size(), m_file) == m_buffer.size();
            m_buffer.clear();
        }
    }

    std::FILE* m_file;
    std::vector<std::uint8_t> m_buffer;
    std::uint64_t m_at = 0;
    bool m_ok = true;
};

class In {
public:
    // Reads from where `file` is, of which `left` bytes remain.
    In(std::FILE* file, std::uint64_t left) : m_file(file), m_left(left), m_buffer(kRoom) {}

    bool ok() const { return m_ok; }
    void fail() { m_ok = false; }

    void bytes(void* to, std::size_t count) {
        auto* out = static_cast<std::uint8_t*>(to);
        while (m_ok && count != 0) {
            if (m_at == m_end) {
                // A long run goes past the buffer, straight to where it is wanted.
                if (count >= kRoom) {
                    if (count > m_left || std::fread(out, 1, count, m_file) != count) {
                        m_ok = false;
                        return;
                    }
                    m_left -= count;
                    return;
                }
                const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(kRoom, m_left));
                if (want == 0 || std::fread(m_buffer.data(), 1, want, m_file) != want) {
                    m_ok = false;
                    return;
                }
                m_left -= want;
                m_at = 0;
                m_end = want;
            }
            const std::size_t take = std::min(count, m_end - m_at);
            std::memcpy(out, m_buffer.data() + m_at, take);
            m_at += take;
            out += take;
            count -= take;
        }
    }

    std::uint8_t u8() {
        std::uint8_t v = 0;
        bytes(&v, 1);
        return v;
    }

    std::uint16_t u16() {
        std::uint8_t b[2] = {};
        bytes(b, 2);
        return static_cast<std::uint16_t>(b[0] << 8 | b[1]);
    }

    std::uint32_t u32() {
        std::uint8_t b[4] = {};
        bytes(b, 4);
        return static_cast<std::uint32_t>(b[0]) << 24 | static_cast<std::uint32_t>(b[1]) << 16
               | static_cast<std::uint32_t>(b[2]) << 8 | static_cast<std::uint32_t>(b[3]);
    }

    std::uint64_t u64() {
        const std::uint64_t high = u32();
        return high << 32 | u32();
    }

    std::int16_t i16() { return static_cast<std::int16_t>(u16()); }
    std::int32_t i32() { return static_cast<std::int32_t>(u32()); }
    float f32() { return std::bit_cast<float>(u32()); }

    std::string text() {
        const std::uint32_t size = u32();
        std::string s;
        if (!m_ok || size > kLongestText) {
            m_ok = false;
            return s;
        }
        s.resize(size);
        bytes(s.data(), size);
        return s;
    }

    // A list's count, when the file can still hold that many items of `item_bytes` or more.
    std::size_t count(std::size_t item_bytes) {
        const std::uint32_t n = u32();
        const std::uint64_t held = m_left + (m_end - m_at);
        if (!m_ok || n > held / std::max<std::size_t>(item_bytes, 1)) {
            m_ok = false;
            return 0;
        }
        return n;
    }

    template <typename T>
    void words(std::vector<T>& v) {
        static_assert(sizeof(T) == 4);
        const std::size_t n = count(4);
        if (!m_ok) {
            return;
        }
        v.resize(n);
        if (kHostOrder) {
            bytes(v.data(), n * 4);
            return;
        }
        for (T& word : v) {
            word = std::bit_cast<T>(u32());
        }
    }

private:
    static constexpr std::size_t kRoom = 64 * 1024;

    std::FILE* m_file;
    std::uint64_t m_left;
    std::vector<std::uint8_t> m_buffer;
    std::size_t m_at = 0;
    std::size_t m_end = 0;
    bool m_ok = true;
};

}  // namespace openrac::scene::bake_wire
