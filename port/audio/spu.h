// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Adapted from ReRAC (https://github.com/re-rac/rerac), crates/rc-game/src/audio.rs:
// ISC License, Copyright (c) 2026 ReRAC contributors.
//
// The voices the sound library drives, as the console's sound processor
// plays them: ADPCM decoded at the voice's address (assets/sound/adpcm.h),
// 4-tap Gaussian interpolation at the pitch step, the envelope (envelope.h)
// and the left / right volume registers, 48 voices summed at 48 kHz. This is
// a model of what a voice outputs, written from public documentation of the
// hardware (psx-spx; PCSX2 and DuckStation behave the same), not an
// emulation of the console: no sound memory, no DMA, no registers beyond
// what a voice's output depends on.
//
// Not modelled (as in ReRAC): the two cores' separate mix stages and their
// saturation (the sum here is exact and clamped once), noise voices, pitch
// modulation by the previous voice, volume sweeps (the sound library never
// enables them).

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <vector>

#include "assets/sound/adpcm.h"
#include "audio/envelope.h"
#include "audio/cell/voice_job.h"
#include "audio/reverb.h"
#include "audio/voice_core.h"

namespace openrac::audio {

inline constexpr int kOutputRate = 48000;
inline constexpr std::size_t kVoiceCount = 48;  // two cores of 24

using SampleData = std::shared_ptr<const std::vector<std::uint8_t>>;

// One queued part of a stream: a body up to and including its end frame.
struct StreamPart {
    SampleData data;
    bool looped = false;  // repeat when it ends with nothing queued behind it
};

class Voice {
public:
    // Key on at byte `start` of sound memory (a bank's sample chunk), with
    // the hardware's loop rules: the loop address latches at a loop-start
    // frame; after an end frame the voice jumps there if the repeat flag is
    // set, else it stops (level 0 at once, psx-spx "Loop End without Repeat").
    void key_on_memory(
        SampleData memory,
        std::size_t start,
        std::uint16_t pitch,
        std::uint16_t adsr1,
        std::uint16_t adsr2
    );

    // Key on a stream: after the end frame of the current part the next
    // queued part starts with the decoder history carried over (the stream
    // player feeds one voice from a ring buffer); the last part repeats when
    // looped, otherwise the voice stops. The file's other flags are ignored
    // (inferred by ReRAC).
    void key_on_stream(
        StreamPart first, std::uint16_t pitch, std::uint16_t adsr1, std::uint16_t adsr2
    );

    void key_off() { m_core.envelope.release(); }

    // Silence at once (a stolen voice, a stopped stream).
    void stop() { m_core.envelope.stop(); }

    bool active() const { return m_core.envelope.phase() != EnvelopePhase::Stopped; }

    // Queue a stream part behind the current one (nothing for a memory voice).
    void queue_part(StreamPart part);

    // A held voice outputs nothing and does not advance (a paused stream);
    // its registers can still be written.
    void set_held(bool held) { m_core.held = held; }

    bool held() const { return m_core.held; }

    // Source samples left in the current stream part (0 for a memory voice).
    std::size_t stream_remaining() const;

    std::uint16_t pitch() const { return m_core.pitch; }

    void set_pitch(std::uint16_t pitch) { m_core.pitch = pitch; }

    // VOLL / VOLR as the sound library writes them (0..0x3fff).
    std::array<std::uint16_t, 2> volume() const { return {m_core.volume[0], m_core.volume[1]}; }

    void set_volume(std::array<std::uint16_t, 2> volume) {
        m_core.volume[0] = volume[0];
        m_core.volume[1] = volume[1];
    }

    // The voice also feeds the reverb (cleared at key on).
    bool reverb() const { return m_reverb; }

    void set_reverb(bool reverb) { m_reverb = reverb; }

    // Bumped at every key on, so an owner can tell a reused voice from its own.
    std::uint32_t generation() const { return m_generation; }

    const Envelope& envelope() const { return m_core.envelope; }

    // The voice's next `frames` samples after the envelope and the volume, each added to its
    // frame's left and right sums.
    void add_to(int* left, int* right, std::size_t frames);

    // The voice as a job's (cell/voice_job.h), when it plays a sound in memory: false for a
    // stream, whose parts are the mixer's own to queue. And the voice as the job left it.
    bool lend(cell::JobVoice& to) const;
    void take_back(const cell::JobVoice& from) { m_core = from.core; }

private:
    void key_on(std::uint16_t pitch, std::uint16_t adsr1, std::uint16_t adsr2);
    void next_block();
    const std::vector<std::uint8_t>* source() const;
    // The 16 bytes at `address` of the voice's data; null past its end.
    const std::uint8_t* frame_at(std::uint32_t address) const;

    VoiceCore m_core;  // what its samples are made from (voice_core.h)
    std::uint32_t m_generation = 0;
    bool m_reverb = false;
    bool m_streaming = false;
    SampleData m_memory;
    StreamPart m_part;
    std::deque<StreamPart> m_queue;
    std::size_t m_part_frame = 0;  // frames played in the current stream part
};

// The master volume stage on the exact sum x of the voices and the reverb:
// x * (reg << 1) as a signed 16-bit level >> 15, clamped to 16 bits. The
// product is taken in 64 bits: many loud voices take a 32-bit product past
// its range (ReRAC hit that with seven missiles at once).
std::int16_t master_out(std::int64_t x, std::uint16_t reg);

// The 48 voices, the reverb, the master volume (0x3fff, as the sound library
// leaves it) and the clamp to 16 bits.
class VoiceMixer {
public:
    std::array<Voice, kVoiceCount>& voices() { return m_voices; }

    const std::array<Voice, kVoiceCount>& voices() const { return m_voices; }

    Voice& voice(std::size_t i) { return m_voices[i]; }

    ReverbEffect& reverb() { return m_reverb; }

    void set_master(std::uint16_t left, std::uint16_t right) { m_master = {left, right}; }

    // The next frames of interleaved stereo, as many as `interleaved` holds whole. No register
    // changes meanwhile, so each voice plays the lot in one go.
    void mix(std::span<std::int16_t> interleaved);

    // Another processor that plays voices for the mixer (a PlayStation 3's SPU,
    // cell/voice_worker.h): given `count` voices, it plays them for `frames` frames into the
    // four rows of `sums` (dry left and right, the send's), which hold nothing before, and
    // leaves the voices as they are after. False when it did not: nothing was changed, and the
    // mixer plays them itself. None by default.
    using Helper = bool (*)(
        cell::JobVoice* voices, std::uint32_t count, std::uint32_t frames,
        int (*sums)[cell::kJobFrames]
    );
    static void set_helper(Helper helper);

    std::size_t active_voices() const;

private:
    std::array<Voice, kVoiceCount> m_voices;
    // The voices a helper is given, and which voice each is.
    std::array<cell::JobVoice, cell::kJobVoices> m_lent;
    std::array<std::uint8_t, cell::kJobVoices> m_lent_voice{};
    std::array<std::uint16_t, 2> m_master{0x3fff, 0x3fff};
    ReverbEffect m_reverb;
};

}  // namespace openrac::audio
