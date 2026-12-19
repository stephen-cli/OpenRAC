// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// A stretch of the voices' mix as a job for one of a PlayStation 3's SPUs (voices.cpp is its
// program, voice_worker.h the mixer's side): the voices that play sounds in memory, each with
// where its sound's bytes are, and the four sums of the stretch's frames they are added to. The
// SPU plays them with the code the mixer's own processor would (voice_core.h) and hands back
// the sums and the voices as they are after the stretch.
//
// The mixer's thread shares the PPU's one core with the game's and the render thread, and a
// voice's sample is integer arithmetic on a hundred bytes: Kerwan's fifteen voices took a
// seventh of one of that core's two hardware threads.
//
// Read by both processors' compilers: numbers of one size on both, addresses as 32 bits.

#pragma once

#include <cstddef>
#include <cstdint>

#include "audio/voice_core.h"

namespace openrac::audio::cell {

inline constexpr std::uint32_t kJobVoices = 48;   // every voice of the mixer
inline constexpr std::uint32_t kJobFrames = 256;  // the most frames of a stretch
inline constexpr std::uint32_t kJobSums = 4;      // dry left and right, the reverb's send's

struct alignas(16) JobVoice {
    VoiceCore core;
    std::uint32_t data = 0;   // the sound's bytes
    std::uint32_t bytes = 0;  // how many
    std::uint32_t send = 0;   // not zero: added to the send's sums, else to the dry ones
};

static_assert(sizeof(JobVoice) == 144, "a voice is the same bytes to the PPU and the SPU");

struct VoiceJob {
    std::uint32_t voices = 0;  // `count` JobVoice, read and written back
    std::uint32_t count = 0;
    std::uint32_t frames = 0;
    std::uint32_t sums = 0;    // kJobSums rows of kJobFrames ints, written
};

struct alignas(128) VoiceQueue {
    std::uint32_t queued = 0;  // jobs ever queued; `job` is the last, and whole before the count
    std::uint32_t quit = 0;    // not zero: the SPU thread ends
    std::uint32_t done = 0;    // 16 bytes whose first word is the jobs ever done, written
    std::uint32_t padding = 0;
    VoiceJob job;
    std::uint32_t unused[24] = {};
};

static_assert(sizeof(VoiceQueue) == 128, "the queue is one transfer");

// The frames of a sound a voice is given at a time: a voice at the pitch it was recorded at
// needs seven for a stretch of 200 frames.
inline constexpr std::uint32_t kWindowFrames = 8;

// The job's voices played for `frames` frames into `sums`, which hold nothing before.
// `fetch(to, address, bytes)` copies main memory from a multiple of 16, a multiple of 16 bytes,
// to `to`, which is at a multiple of 16 too.
template <class Fetch>
inline void mix_voices(
    JobVoice* voices, std::uint32_t count, std::uint32_t frames, int (*sums)[kJobFrames],
    Fetch&& fetch
) {
    constexpr std::uint32_t kFrame = static_cast<std::uint32_t>(assets::kAdpcmFrameBytes);
    alignas(16) static std::uint8_t window[(kWindowFrames + 1) * kFrame];

    for (std::uint32_t i = 0; i < count; ++i) {
        JobVoice& voice = voices[i];
        // The stretch of the sound the window holds, and where its first byte is in it.
        std::uint32_t held_from = 0;
        std::uint32_t held_bytes = 0;
        std::uint32_t skipped = 0;
        const auto frame_at = [&](std::uint32_t address) -> const std::uint8_t* {
            if (address + kFrame > voice.bytes || address + kFrame < address) {
                return nullptr;
            }
            if (address < held_from || address + kFrame > held_from + held_bytes) {
                const std::uint32_t at = voice.data + address;
                const std::uint32_t left = voice.bytes - address;
                held_from = address;
                held_bytes = left < kWindowFrames * kFrame ? left : kWindowFrames * kFrame;
                skipped = at & 15;
                fetch(window, at - skipped, (skipped + held_bytes + 15) & ~15u);
            }
            return window + skipped + (address - held_from);
        };
        const std::uint32_t row = voice.send != 0 ? 2 : 0;
        play(voice.core, sums[row], sums[row + 1], frames, [&](VoiceCore& core) {
            next_memory_block(core, frame_at);
        });
    }
}

}  // namespace openrac::audio::cell
