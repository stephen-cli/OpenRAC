// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Adapted from ReRAC (https://github.com/re-rac/rerac), crates/rc-game/src/audio.rs:
// ISC License, Copyright (c) 2026 ReRAC contributors.
//
// The voices and the mixer (spu.h).

#include "audio/spu.h"

#include <algorithm>

namespace openrac::audio {

void Voice::key_on(std::uint16_t pitch, std::uint16_t adsr1, std::uint16_t adsr2) {
    m_core.history = {};
    std::fill_n(m_core.samples, VoiceCore::kCarried, std::int16_t{0});
    m_core.counter = 0;
    m_part_frame = 0;
    m_core.pitch = pitch;
    m_core.envelope.set_registers(adsr1, adsr2);
    ++m_generation;
    m_reverb = false;
    m_core.held = false;
    load_frame(m_core, frame_at(m_core.address));
    m_core.envelope.attack();
}

void Voice::key_on_memory(
    SampleData memory,
    std::size_t start,
    std::uint16_t pitch,
    std::uint16_t adsr1,
    std::uint16_t adsr2
) {
    m_streaming = false;
    m_memory = std::move(memory);
    m_part = {};
    m_queue.clear();
    m_core.address = static_cast<std::uint32_t>(start);
    m_core.loop_address = m_core.address;
    key_on(pitch, adsr1, adsr2);
}

void Voice::key_on_stream(
    StreamPart first, std::uint16_t pitch, std::uint16_t adsr1, std::uint16_t adsr2
) {
    m_streaming = true;
    m_memory = nullptr;
    m_part = std::move(first);
    m_queue.clear();
    m_core.address = 0;
    m_core.loop_address = 0;
    key_on(pitch, adsr1, adsr2);
}

void Voice::queue_part(StreamPart part) {
    // Parts queued on a voice that is not a stream have nowhere to play, so they are ignored.
    if (m_streaming) {
        m_queue.push_back(std::move(part));
    }
}

const std::vector<std::uint8_t>* Voice::source() const {
    return m_streaming ? m_part.data.get() : m_memory.get();
}

std::size_t Voice::stream_remaining() const {
    // Nothing is left to play on a voice that is not streaming or has no part loaded.
    if (!m_streaming || !m_part.data) {
        return 0;
    }

    const std::size_t frames = m_part.data->size() / assets::kAdpcmFrameBytes;
    const std::size_t left = frames > m_part_frame ? frames - m_part_frame : 0;
    const std::size_t in_block = m_core.counter >> 12;
    const std::size_t total = left * assets::kAdpcmFrameSamples;
    return total > in_block ? total - in_block : 0;
}

const std::uint8_t* Voice::frame_at(std::uint32_t address) const {
    const std::vector<std::uint8_t>* data = source();

    // No frame rather than an out-of-range read when the address is past the end of the data.
    if (data == nullptr || address + assets::kAdpcmFrameBytes > data->size()) {
        return nullptr;
    }

    return data->data() + address;
}

void Voice::next_block() {
    if (!m_streaming) {
        next_memory_block(m_core, [this](std::uint32_t address) { return frame_at(address); });
        return;
    }

    carry_samples(m_core);

    // The end flag says this was the last block of the stream part: the stream goes on to its
    // next queued part.
    if ((m_core.flags & assets::kAdpcmFlagEnd) != 0) {
        // The loop address restarts in that part.
        if (!m_queue.empty()) {
            m_part = std::move(m_queue.front());
            m_queue.pop_front();
        } else if (!m_part.looped) {
            // With nothing queued a stream part either repeats itself (looped) or ends the
            // voice.
            m_core.envelope.stop();
            return;
        }

        m_core.address = 0;
        m_core.loop_address = 0;
        m_part_frame = 0;
    } else {
        m_core.address += static_cast<std::uint32_t>(assets::kAdpcmFrameBytes);
        ++m_part_frame;
    }

    load_frame(m_core, frame_at(m_core.address));
}

void Voice::add_to(int* left, int* right, std::size_t frames) {
    play(m_core, left, right, frames, [this](VoiceCore&) { next_block(); });
}

bool Voice::lend(cell::JobVoice& to) const {
    if (m_streaming || !m_memory) {
        return false;
    }

    to.core = m_core;
    to.data = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(m_memory->data()));
    to.bytes = static_cast<std::uint32_t>(m_memory->size());
    to.send = m_reverb ? 1 : 0;
    return true;
}

std::int16_t master_out(std::int64_t x, std::uint16_t reg) {
    const std::int64_t level = static_cast<std::int16_t>(reg << 1);
    return static_cast<std::int16_t>(std::clamp<std::int64_t>((x * level) >> 15, -32768, 32767));
}

namespace {

VoiceMixer::Helper g_helper = nullptr;

}  // namespace

void VoiceMixer::set_helper(Helper helper) {
    g_helper = helper;
}

void VoiceMixer::mix(std::span<std::int16_t> interleaved) {
    // The sums of a stretch of frames: the voices heard dry, and those that also feed the reverb
    // (its send, before the master volume).
    int sums[cell::kJobSums][cell::kJobFrames];
    int* const dry_left = sums[0];
    int* const dry_right = sums[1];
    int* const send_left = sums[2];
    int* const send_right = sums[3];
    const bool reverb = m_reverb.active();

    for (std::size_t done = 0; done + 1 < interleaved.size();) {
        const std::size_t frames =
            std::min<std::size_t>(cell::kJobFrames, (interleaved.size() - done) / 2);
        for (auto& row : sums) {
            std::fill_n(row, frames, 0);
        }

        // The voices a helper plays, when there is one; the rest are played here.
        std::uint32_t lent = 0;
        std::uint64_t lent_voices = 0;
        if (g_helper != nullptr) {
            for (std::size_t i = 0; i < m_voices.size(); ++i) {
                const Voice& v = m_voices[i];
                if (v.active() && !v.held() && v.lend(m_lent[lent])) {
                    m_lent_voice[lent++] = static_cast<std::uint8_t>(i);
                }
            }
            if (lent != 0
                && g_helper(m_lent.data(), lent, static_cast<std::uint32_t>(frames), sums)) {
                for (std::uint32_t i = 0; i < lent; ++i) {
                    m_voices[m_lent_voice[i]].take_back(m_lent[i]);
                    lent_voices |= std::uint64_t{1} << m_lent_voice[i];
                }
            }
        }

        for (std::size_t i = 0; i < m_voices.size(); ++i) {
            Voice& v = m_voices[i];
            if (!v.active() || v.held() || (lent_voices >> i & 1) != 0) {
                continue;
            }
            if (v.reverb()) {
                v.add_to(send_left, send_right, frames);
            } else {
                v.add_to(dry_left, dry_right, frames);
            }
        }

        for (std::size_t f = 0; f < frames; ++f) {
            std::int64_t left = std::int64_t{dry_left[f]} + send_left[f];
            std::int64_t right = std::int64_t{dry_right[f]} + send_right[f];

            // The reverb is added only when an effect is set, so that unused effects cost nothing.
            if (reverb) {
                const auto wet = m_reverb.run({send_left[f], send_right[f]});
                left += wet[0];
                right += wet[1];
            }

            interleaved[done + f * 2] = master_out(left, m_master[0]);
            interleaved[done + f * 2 + 1] = master_out(right, m_master[1]);
        }

        done += frames * 2;
    }
}

std::size_t VoiceMixer::active_voices() const {
    return static_cast<std::size_t>(
        std::count_if(m_voices.begin(), m_voices.end(), [](const Voice& v) { return v.active(); })
    );
}

}  // namespace openrac::audio
