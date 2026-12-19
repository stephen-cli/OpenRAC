// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Adapted from ReRAC (https://github.com/re-rac/rerac), crates/rc-formats/src/vag.rs:
// ISC License, Copyright (c) 2026 ReRAC contributors.
//
// One frame of the console sound processor's ADPCM (adpcm.h), decoded as the port plays it. On
// its own, and of the language's oldest parts alone, for the code a voice's samples are made by
// on any processor (audio/voice_core.h).

#pragma once

#include <cstddef>
#include <cstdint>

namespace openrac::assets {

inline constexpr std::size_t kAdpcmFrameBytes = 16;
inline constexpr std::size_t kAdpcmFrameSamples = 28;

// Frame flags (byte 1).
inline constexpr std::uint8_t kAdpcmFlagEnd = 1;
inline constexpr std::uint8_t kAdpcmFlagRepeat = 2;
inline constexpr std::uint8_t kAdpcmFlagLoopStart = 4;

// The decoder's history: the two previous output samples (h1 the newest),
// zero when a voice keys on.
struct AdpcmHistory {
    int h1 = 0;
    int h2 = 0;
};

// The prediction coefficients (in 1/64), indexed by the filter nibble: the
// hardware's, as psx-spx lists them.
inline constexpr int kAdpcmPositive[5] = {0, 60, 115, 98, 122};
inline constexpr int kAdpcmNegative[5] = {0, 0, -52, -55, -60};

// Decodes one frame (`frame` holds at least 16 bytes) into `out`'s 28 samples with the rounded
// prediction (AdpcmRounding::Rounded) and updates `history`. The disc only uses shift 0..12 and
// filter 0..4; a larger filter is clamped to 4, a larger shift applied as given.
inline void decode_adpcm_frame_rounded(
    const std::uint8_t* frame, AdpcmHistory& history, std::int16_t* out
) {
    const int shift = frame[0] & 0x0f;
    const int filter = (frame[0] >> 4) < 4 ? (frame[0] >> 4) : 4;
    const int k0 = kAdpcmPositive[filter];
    const int k1 = kAdpcmNegative[filter];
    int h1 = history.h1;
    int h2 = history.h2;

    // A frame holds two samples per byte after its 2-byte header, low nibble first.
    for (std::size_t i = 0; i < kAdpcmFrameSamples; ++i) {
        const int nibble = (frame[2 + i / 2] >> ((i & 1) * 4)) & 0x0f;
        // The nibble is the top four bits of a signed 16-bit value.
        int s = static_cast<std::int16_t>(static_cast<std::uint16_t>(nibble << 12)) >> shift;
        // Half a step is added before the shift.
        s += (k0 * h1 + k1 * h2 + 32) >> 6;
        s = s < -32768 ? -32768 : (s > 32767 ? 32767 : s);
        h2 = h1;
        h1 = s;
        out[i] = static_cast<std::int16_t>(s);
    }

    history.h1 = h1;
    history.h2 = h2;
}

}  // namespace openrac::assets
