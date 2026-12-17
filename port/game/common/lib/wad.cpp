// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The asset readers' WAD decompressor (assets/disc/wad.h), for the games' own
// code: the games decompress their level data in memory with a hand-written
// routine the port answers with this.

#include <cstdint>
#include <cstring>

#include "assets/disc/wad.h"
#include "common/log.h"
#include "openrac/guest.h"

// Decompresses the WAD stream of game memory at src into game memory at dst (at
// most capacity bytes) and returns how many bytes it wrote; 0 when src holds no
// WAD stream or a malformed one.
extern "C" uint32_t openrac_lib_wad_decompress(gaddr src, gaddr dst, uint32_t capacity) {
    using namespace openrac::assets;
    u8 head[disc::kWadHeaderSize];
    openrac_guest_export(head, src, sizeof head);
    const ByteView header(head, sizeof head);
    if (!disc::is_wad(header)) {
        return 0;
    }
    try {
#if defined(OPENRAC_MIRRORED_MEMORY)
        // The stream's bytes in a row, which mirrored game memory does not hold (guest.h).
        std::vector<u8> kept(disc::wad_compressed_size(header));
        openrac_guest_export(kept.data(), src, kept.size());
        const ByteView stream(kept.data(), kept.size());
#else
        const ByteView stream(static_cast<const u8*>(G(src)), disc::wad_compressed_size(header));
#endif
        // Piece by piece into game memory: a level's core data is tens of megabytes, which a
        // console in the middle of a level load has no second copy's room for.
        std::uint64_t made = 0;
        disc::wad_decompress(stream, [&](const u8* piece, std::size_t size) {
            if (made + size <= capacity) {
                openrac_guest_import(dst + static_cast<gaddr>(made), piece, size);
            }
            made += size;
        });
        if (made > capacity) {
            openrac::log::warn("a WAD output needs {} bytes but its buffer holds {}", made, capacity);
            return 0;
        }
        return static_cast<uint32_t>(made);
    } catch (const AssetError& error) {
        openrac::log::warn("a WAD stream the game decompresses is malformed: {}", error.what());
        return 0;
    }
}
