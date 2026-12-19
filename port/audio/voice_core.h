// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Adapted from ReRAC (https://github.com/re-rac/rerac), crates/rc-game/src/audio.rs:
// ISC License, Copyright (c) 2026 ReRAC contributors.
//
// What a voice's samples are made from, and the loop that makes them (spu.h has the voice
// itself): the decoded block with the three samples before it, the position in it, the
// envelope, the pitch and the two volumes. No memory of its own and of the language's oldest
// parts alone: the same code plays a voice on the processor the mixer runs on and on one of a
// PlayStation 3's SPUs (audio/cell), which is handed a voice as these bytes. Its numbers are of
// one size on both.

#pragma once

#include <cstddef>
#include <cstdint>

#include "assets/sound/adpcm_frame.h"
#include "audio/envelope.h"
#include "audio/gaussian.h"

namespace openrac::audio {

struct VoiceCore {
    // The last three samples of the block before, then the block: the interpolation's four taps
    // are side by side whatever the position.
    static constexpr std::size_t kCarried = 3;

    Envelope envelope;
    std::uint16_t pitch = 0;
    std::uint16_t volume[2] = {0, 0};  // VOLL / VOLR as the sound library writes them
    std::uint8_t flags = 0;            // the block's (its frame's second byte)
    bool held = false;
    assets::AdpcmHistory history;
    std::uint32_t counter = 0;       // the position in the block, 12 fraction bits
    std::uint32_t address = 0;       // the block's frame in the voice's data (NAX)
    std::uint32_t loop_address = 0;  // LSA
    std::int16_t samples[kCarried + assets::kAdpcmFrameSamples] = {};
};

// The frame at the voice's address becomes its block; no frame there (past the data, a
// malformed sample) is silence.
inline void load_frame(VoiceCore& v, const std::uint8_t* frame) {
    if (frame == nullptr) {
        v.envelope.stop();
        return;
    }

    v.flags = frame[1];
    assets::decode_adpcm_frame_rounded(frame, v.history, v.samples + VoiceCore::kCarried);

    // A loop-start flag marks where a loop jumps back to, so the voice remembers the address.
    if ((v.flags & assets::kAdpcmFlagLoopStart) != 0) {
        v.loop_address = v.address;
    }
}

// The block's last three samples, kept for the next one's first.
inline void carry_samples(VoiceCore& v) {
    for (std::size_t i = 0; i < VoiceCore::kCarried; ++i) {
        v.samples[i] = v.samples[assets::kAdpcmFrameSamples + i];
    }
}

// The next block of a sound in memory, by the hardware's loop rules: after an end frame the
// voice jumps to the loop address if the repeat flag is set, else it stops.
// `frame_at(address)` is the 16 bytes at `address` of the sound's data, null past its end.
template <class FrameAt>
inline void next_memory_block(VoiceCore& v, FrameAt&& frame_at) {
    carry_samples(v);

    if ((v.flags & assets::kAdpcmFlagEnd) != 0) {
        v.address = v.loop_address;

        // Without the repeat flag the voice stops at the end instead of looping.
        if ((v.flags & assets::kAdpcmFlagRepeat) == 0) {
            v.envelope.stop();
            return;
        }
    } else {
        v.address += static_cast<std::uint32_t>(assets::kAdpcmFrameBytes);
    }

    load_frame(v, frame_at(v.address));
}

// The voice's next `frames` samples after the envelope and the volume, each added to its
// frame's left and right sums. `next_block(v)` makes the block after the voice's its block.
template <class NextBlock>
inline void play(VoiceCore& v, int* left, int* right, std::size_t frames, NextBlock&& next_block) {
    const int left_level = static_cast<std::int16_t>(v.volume[0] << 1);
    const int right_level = static_cast<std::int16_t>(v.volume[1] << 1);
    const std::uint32_t step = v.pitch < 0x3fff ? v.pitch : 0x3fff;
    // The position and the envelope are the loop's own while it runs: the sums it adds to could
    // be any of the voice's numbers as far as the compiler knows, and each would be read again
    // after every store.
    Envelope envelope = v.envelope;
    std::uint32_t counter = v.counter;

    // A stopped or held voice outputs silence and does not advance.
    for (std::size_t f = 0; f < frames && envelope.phase() != EnvelopePhase::Stopped && !v.held;
         ++f) {
        // The four samples up to the position's: the first three of a block reach into the one
        // before.
        const int interpolated = static_cast<std::int16_t>(
            gaussian_interpolate((counter >> 4) & 0xff, v.samples + (counter >> 12))
        );
        const int sample = static_cast<std::int16_t>((interpolated * envelope.level()) >> 15);
        left[f] += static_cast<std::int16_t>((sample * left_level) >> 15);
        right[f] += static_cast<std::int16_t>((sample * right_level) >> 15);
        counter += step;

        // A step can cross more than one block at a high pitch, so decode until the position is
        // within the current block.
        if ((counter >> 12) >= assets::kAdpcmFrameSamples) {
            v.envelope = envelope;
            do {
                counter -= static_cast<std::uint32_t>(assets::kAdpcmFrameSamples) << 12;
                next_block(v);
                // Stop early when the end of the sound stopped the voice: the rest of the step
                // has nothing to play.
            } while ((counter >> 12) >= assets::kAdpcmFrameSamples
                     && v.envelope.phase() != EnvelopePhase::Stopped);
            envelope = v.envelope;
        }

        envelope.run();
    }

    v.envelope = envelope;
    v.counter = counter;
}

}  // namespace openrac::audio
