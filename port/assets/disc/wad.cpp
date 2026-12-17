// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Adapted from ReRAC (https://github.com/re-rac/rerac), crates/rc-formats/src/wad.rs and
// docs/formats/disc_layout.md section 3: ISC License, Copyright (c) 2026 ReRAC contributors.
//
// WAD decompression and compression. Packet kinds, by flag byte:
//
//   0x00..0x0f  literal run (4..273 bytes); never followed by another one
//   0x10..0x1f  far match (displacement 0x4000 * (A + 1) + 14 bits), or, with
//               a zero displacement, the pad (skip to the next 0x1000 bytes of
//               the stream) and dummy (only a little literal) packets
//   0x20..0x3f  medium and big match (displacement 1..16384, 3..288 bytes)
//   0x40..0xff  little match (displacement 1..2048, 3..8 bytes)
//
// Every match and the dummy packet end with 0..3 "little literal" bytes, their
// count in the low two bits of the packet's second-to-last byte.

#include "assets/disc/wad.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "common/byte_order.h"

namespace openrac::assets::disc {

namespace {

constexpr u8 kMagic[3] = {'W', 'A', 'D'};

// Encoder limits (ReRAC's disc_layout.md 3.5).
constexpr std::size_t kChunk = 0x2000;         // no packet crosses a chunk of the stream
constexpr std::size_t kMaxLiteral = 273;       // one literal packet
constexpr std::size_t kMaxMatch = 288;         // a big match
constexpr std::size_t kMaxFarMatch = 264;      // a big far match
constexpr std::size_t kMediumWindow = 0x4000;  // medium and big matches
constexpr std::size_t kFarWindow = 32704;      // far matches with A = 0, as Wrench's matcher
constexpr std::size_t kLittleWindow = 2048;
constexpr std::size_t kLittleMaxLength = 8;
constexpr std::size_t kHashBits = 15;
constexpr int kChainLimit = 32;
constexpr u8 kFiller = 0xee;  // the conventional filler after a pad packet

}  // namespace

bool is_wad(ByteView bytes) {
    return bytes.size() >= kWadHeaderSize && std::memcmp(bytes.data(), kMagic, 3) == 0;
}

u32 wad_compressed_size(ByteView bytes) {
    // Only streams that start with the WAD header have a compressed size.
    if (!is_wad(bytes)) {
        fail("not a WAD stream");
    }

    return bytes.u32_at(3);
}

namespace {

// The decoder's output kept whole.
struct WholeOutput {
    std::vector<u8> bytes;

    std::size_t made() const { return bytes.size(); }

    void literal(const u8* from, std::size_t n) { bytes.insert(bytes.end(), from, from + n); }

    // Byte by byte: a match that overlaps its own output repeats it (run-length expansion).
    void match(std::size_t displacement, std::size_t length) {
        const std::size_t source = bytes.size() - displacement;

        for (std::size_t i = 0; i < length; ++i) {
            bytes.push_back(bytes[source + i]);
        }
    }
};

// The decoder's output handed on in pieces: only the bytes a match can still reach are kept.
class PiecewiseOutput {
public:
    explicit PiecewiseOutput(const WadWrite& write) : m_write(write), m_kept(kKept + kPiece) {}

    std::size_t made() const { return m_made; }

    void literal(const u8* from, std::size_t n) {
        room(n);
        std::memcpy(m_kept.data() + m_used, from, n);
        m_used += n;
        m_made += n;
    }

    void match(std::size_t displacement, std::size_t length) {
        room(length);
        u8* const to = m_kept.data() + m_used;

        for (std::size_t i = 0; i < length; ++i) {
            to[i] = to[i - displacement];
        }

        m_used += length;
        m_made += length;
    }

    void finish() {
        m_write(m_kept.data() + m_handed, m_used - m_handed);
        m_handed = m_used;
    }

private:
    // The farthest a match reaches back is 0x4000 * 2 + 0x3fff bytes.
    static constexpr std::size_t kKept = 0x10000;
    static constexpr std::size_t kPiece = 0x40000;

    // Room for n more bytes (a packet makes 288 at most): when the buffer is full, what has not
    // been handed on is, and the last kKept bytes move to its start.
    void room(std::size_t n) {
        if (m_used + n <= m_kept.size()) {
            return;
        }

        finish();
        std::memmove(m_kept.data(), m_kept.data() + m_used - kKept, kKept);
        m_used = kKept;
        m_handed = kKept;
    }

    const WadWrite& m_write;
    std::vector<u8> m_kept;
    std::size_t m_used = 0;    // bytes of m_kept filled
    std::size_t m_handed = 0;  // of them, handed to m_write
    std::size_t m_made = 0;    // bytes of output so far
};

// The decoder's stream held whole.
class WholeInput {
public:
    explicit WholeInput(ByteView bytes) : m_stream(bytes.data() + kWadHeaderSize) {
        const std::size_t total = wad_compressed_size(bytes);

        // The size must cover the header and fit the buffer given.
        if (total < kWadHeaderSize || total > bytes.size()) {
            fail("WAD: compressed size {:#x} exceeds the {:#x}-byte buffer", total, bytes.size());
        }

        m_end = total - kWadHeaderSize;
    }

    // The stream's bytes after its header.
    std::size_t end() const { return m_end; }

    // `n` bytes of them at `ptr`, in a row; inside the stream, as the decoder has checked.
    const u8* at(std::size_t ptr, std::size_t) { return m_stream + ptr; }

private:
    const u8* m_stream;
    std::size_t m_end = 0;
};

// The decoder's stream fetched a piece at a time, as the decoder comes to it.
class PiecewiseInput {
public:
    explicit PiecewiseInput(const WadRead& read) : m_read(read), m_kept(kPiece) {
        u8 header[kWadHeaderSize];
        m_read(0, header, sizeof header);
        const std::size_t total = wad_compressed_size(ByteView(header, sizeof header));

        // The size must cover the header.
        if (total < kWadHeaderSize) {
            fail("WAD: compressed size {:#x} is less than its header", total);
        }

        m_end = total - kWadHeaderSize;
    }

    std::size_t end() const { return m_end; }

    // The decoder asks for 273 bytes at most (a literal packet), never from before what it last
    // asked for.
    const u8* at(std::size_t ptr, std::size_t n) {
        if (ptr < m_from || ptr + n > m_from + m_have) {
            m_from = ptr;
            m_have = std::min(m_kept.size(), m_end - ptr);
            m_read(kWadHeaderSize + ptr, m_kept.data(), m_have);
        }

        return m_kept.data() + (ptr - m_from);
    }

private:
    static constexpr std::size_t kPiece = 0x10000;

    const WadRead& m_read;
    std::vector<u8> m_kept;
    std::size_t m_from = 0;  // the place in the stream of m_kept's first byte
    std::size_t m_have = 0;  // bytes of m_kept read
    std::size_t m_end = 0;
};

template <typename Input, typename Output>
void decode(Input& in, Output& out) {
    const std::size_t end = in.end();
    std::size_t ptr = 0;

    auto next = [&]() -> u8 {
        // A read past the stream's end means it was cut short.
        if (ptr >= end) {
            fail("WAD: read past the end of the stream");
        }

        return *in.at(ptr++, 1);
    };
    auto literals = [&](std::size_t n) {
        // A literal run past the end means the stream was cut short.
        if (end - ptr < n) {
            fail("WAD: a literal runs past the end of the stream");
        }

        out.literal(in.at(ptr, n), n);
        ptr += n;
    };
    auto copy_match = [&](std::size_t displacement, std::size_t length) {
        // A match cannot point before the start of the output.
        if (displacement == 0 || displacement > out.made()) {
            fail("WAD: a match starts before the output");
        }

        out.match(displacement, length);
    };

    // Decode packets until the stream is used up.
    while (ptr < end) {
        const u8 flag = next();

        // A flag below 0x10 starts a literal run.
        if (flag < 0x10) {
            const std::size_t n = flag == 0 ? std::size_t{next()} + 18 : std::size_t{flag} + 3;
            literals(n);

            // The format never puts two literal runs in a row, so a second one means a damaged
            // stream.
            if (ptr < end && *in.at(ptr, 1) < 0x10) {
                fail("WAD: two literal packets in a row");
            }

            continue;
        }

        std::size_t length = 0;
        std::size_t displacement = 0;
        u8 little = 0;

        // Flags 0x10 to 0x1f are far matches.
        if (flag < 0x20) {
            std::size_t ml = flag & 7;

            // A zero length field means the length follows in the next byte.
            if (ml == 0) {
                ml = std::size_t{next()} + 7;
            }

            const u8 b0 = next();
            const u8 b1 = next();
            const std::size_t a = (flag >> 3) & 1;
            const std::size_t far = std::size_t{b1} * 0x40 + (b0 >> 2);

            // A far match with no displacement is the padding code or the end of the stream.
            if (a == 0 && far == 0) {
                // A length other than 1 is padding: the stream goes on at the next 0x1000 boundary.
                if (ml != 1) {
                    ptr = (ptr + 0xfff) & ~std::size_t{0xfff};  // pad: on at the next 0x1000
                    continue;
                }

                literals(b0 & 3);  // dummy
                continue;
            }

            // Bit 3 extends the window (the form verified on the NTSC-U disc).
            displacement = 0x4000 * (a + 1) + far;
            length = ml + 2;
            little = b0;
        } else if (flag < 0x40) {
            std::size_t ml = flag & 0x1f;

            // A zero length field means the length follows in the next byte.
            if (ml == 0) {
                ml = std::size_t{next()} + 0x1f;
            }

            length = ml + 2;
            const u8 b1 = next();
            const u8 b2 = next();
            displacement = std::size_t{b2} * 0x40 + (b1 >> 2) + 1;
            little = b1;
        } else {
            const u8 b1 = next();
            length = (flag >> 5) + 1;
            displacement = std::size_t{b1} * 8 + ((flag >> 2) & 7) + 1;
            little = flag;
        }

        copy_match(displacement, length);
        literals(little & 3);
    }
}

}  // namespace

std::vector<u8> wad_decompress(ByteView bytes) {
    WholeInput in(bytes);
    WholeOutput out;
    out.bytes.reserve((in.end() + kWadHeaderSize) * 2);
    decode(in, out);
    return std::move(out.bytes);
}

void wad_decompress(const WadRead& read, const WadWrite& write) {
    PiecewiseInput in(read);
    PiecewiseOutput out(write);
    decode(in, out);
    out.finish();
}

namespace {

class Encoder {
public:
    explicit Encoder(ByteView data) : m_data(data) {
        static constexpr u8 kHeader[kWadHeaderSize] =
            {'W', 'A', 'D', 0, 0, 0, 0, 'O', 'P', 'E', 'N', 'R', 'A', 'C', 0, 0};
        m_out.assign(std::begin(kHeader), std::end(kHeader));
    }

    // A literal run with no packet before it to carry it.
    void free_literals(std::size_t at, std::size_t n) {
        // No bytes need no packet.
        if (n == 0) {
            return;
        }

        // A run of 3 bytes or less is carried by a dummy packet.
        if (n <= 3) {
            dummy(at, n);
            return;
        }

        bool first = true;

        // Cut long runs into pieces a literal packet can hold.
        while (n > 0) {
            std::size_t chunk = std::min(n, kMaxLiteral);

            // The rest of a run may not be 1 to 3 bytes, which no literal packet could carry.
            if (n - chunk > 0 && n - chunk < 4) {
                chunk = n - 4;  // leave a run a literal packet can carry
            }

            // Literal packets are never adjacent, so a dummy goes between pieces.
            if (!first) {
                dummy(at, 0);  // literal packets are never adjacent
            }

            literal_packet(at, chunk);
            at += chunk;
            n -= chunk;
            first = false;
        }
    }

    // A match followed by `little` (0..3) literal bytes from `at`.
    void match(std::size_t length, std::size_t displacement, std::size_t at, std::size_t little) {
        const u8 l = static_cast<u8>(little);
        u8 head[4];
        std::size_t size = 0;

        // The shortest form fits a short match at a short distance.
        if (length <= kLittleMaxLength && displacement <= kLittleWindow) {
            const std::size_t d = displacement - 1;
            head[size++] = static_cast<u8>(((length - 1) << 5) | ((d & 7) << 2) | l);
            head[size++] = static_cast<u8>(d >> 3);
        } else if (displacement <= kMediumWindow) {
            const std::size_t d = displacement - 1;

            // A medium match of up to 33 bytes puts its length in the flag.
            if (length <= 33) {
                head[size++] = static_cast<u8>(0x20 | (length - 2));
            } else {
                head[size++] = 0x20;
                head[size++] = static_cast<u8>(length - 33);
            }

            head[size++] = static_cast<u8>(((d & 63) << 2) | l);
            head[size++] = static_cast<u8>(d >> 6);
        } else {
            const std::size_t far = displacement - 0x4000;

            // A far match of up to 9 bytes puts its length in the flag.
            if (length <= 9) {
                head[size++] = static_cast<u8>(0x10 | (length - 2));
            } else {
                head[size++] = 0x10;
                head[size++] = static_cast<u8>(length - 9);
            }

            head[size++] = static_cast<u8>(((far & 63) << 2) | l);
            head[size++] = static_cast<u8>(far >> 6);
        }

        packet({head, size}, at, little);
    }

    std::vector<u8> finish() {
        const u32 total = byte_order::from_little_endian(static_cast<u32>(m_out.size()));
        std::memcpy(m_out.data() + 3, &total, sizeof total);
        return std::move(m_out);
    }

private:
    void literal_packet(std::size_t at, std::size_t n) {
        u8 head[2];
        std::size_t size = 0;

        // A run of up to 18 bytes puts its length in the flag.
        if (n <= 18) {
            head[size++] = static_cast<u8>(n - 3);
        } else {
            head[size++] = 0;
            head[size++] = static_cast<u8>(n - 18);
        }

        packet({head, size}, at, n);
    }

    void dummy(std::size_t at, std::size_t n) {
        const u8 head[3] = {0x11, static_cast<u8>(n), 0x00};
        packet(head, at, n);
    }

    // Writes a packet and its trailing bytes, after a pad when it would cross
    // a chunk (with room left for the 3-byte pad itself).
    void packet(std::span<const u8> head, std::size_t at, std::size_t trailing) {
        const std::size_t size = head.size() + trailing;
        const std::size_t offset = m_out.size() - kWadHeaderSize;

        // A packet must not straddle a chunk, so pad out the chunk first.
        if (offset % kChunk + size > kChunk - 3) {
            m_out.insert(m_out.end(), {0x12, 0x00, 0x00});

            // Fill with the filler byte until the chunk boundary.
            while ((m_out.size() - kWadHeaderSize) % kChunk != 0) {
                m_out.push_back(kFiller);
            }
        }

        m_out.insert(m_out.end(), head.begin(), head.end());
        m_out.insert(m_out.end(), m_data.data() + at, m_data.data() + at + trailing);
    }

    ByteView m_data;
    std::vector<u8> m_out;
};

struct Match {
    std::size_t at;
    std::size_t length;
    std::size_t displacement;
};

// Greedy hash-chain matching over three-byte prefixes.
std::vector<Match> find_matches(ByteView data) {
    const u8* d = data.data();
    const std::size_t n = data.size();
    std::vector<Match> matches;

    // Data shorter than the minimum match has none.
    if (n < 3) {
        return matches;
    }

    std::vector<s64> head(std::size_t{1} << kHashBits, -1);
    std::vector<s64> prev(n, -1);
    auto hash = [&](std::size_t i) {
        const u32 v = u32{d[i]} | u32{d[i + 1]} << 8 | u32{d[i + 2]} << 16;
        return static_cast<std::size_t>((v * 2654435761u) >> (32 - kHashBits));
    };
    auto insert = [&](std::size_t i) {
        // Only positions with three bytes left can be hashed.
        if (i + 3 <= n) {
            const std::size_t h = hash(i);
            prev[i] = head[h];
            head[h] = static_cast<s64>(i);
        }
    };
    std::size_t i = 0;

    // Walk the data, looking for the longest match at each position.
    while (i + 3 <= n) {
        std::size_t best = 0;
        std::size_t best_displacement = 0;
        s64 candidate = head[hash(i)];

        // Follow the hash chain of earlier positions with the same three bytes, up to a limit.
        for (int chain = 0; candidate >= 0 && chain < kChainLimit; ++chain) {
            const std::size_t c = static_cast<std::size_t>(candidate);
            const std::size_t displacement = i - c;

            // Positions beyond the far window cannot be reached, and the chain only gets farther.
            if (displacement > kFarWindow) {
                break;
            }

            const std::size_t limit =
                std::min(n - i, displacement > kMediumWindow ? kMaxFarMatch : kMaxMatch);
            std::size_t length = 0;

            // Extend the match for as long as the bytes agree.
            while (length < limit && d[c + length] == d[i + length]) {
                ++length;
            }

            // Keep the longest match found.
            if (length > best) {
                best = length;
                best_displacement = displacement;

                // A match at the limit cannot be beaten.
                if (length == limit) {
                    break;
                }
            }

            candidate = prev[c];
        }

        // Matches shorter than 3 bytes are not worth a packet.
        if (best >= 3) {
            matches.push_back({i, best, best_displacement});

            // Hash the bytes inside the match so later positions can match them.
            for (std::size_t k = 0; k < best; ++k) {
                insert(i + k);
            }

            i += best;
        } else {
            insert(i);
            ++i;
        }
    }

    return matches;
}

}  // namespace

std::vector<u8> wad_compress(ByteView data) {
    const std::vector<Match> matches = find_matches(data);
    Encoder e(data);
    e.free_literals(0, matches.empty() ? data.size() : matches.front().at);

    // Emit each match with the literals that follow it.
    for (std::size_t k = 0; k < matches.size(); ++k) {
        const Match& m = matches[k];
        const std::size_t after = m.at + m.length;
        const std::size_t next = k + 1 < matches.size() ? matches[k + 1].at : data.size();
        const std::size_t run = next - after;

        // A run of up to 3 literals rides in the match's own packet.
        if (run <= 3) {
            e.match(m.length, m.displacement, after, run);
        } else {
            e.match(m.length, m.displacement, after, 0);
            e.free_literals(after, run);
        }
    }

    return e.finish();
}

}  // namespace openrac::assets::disc
