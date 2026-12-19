// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Adapted from ReRAC (https://github.com/re-rac/rerac), crates/rc-game/src/audio.rs:
// ISC License, Copyright (c) 2026 ReRAC contributors.
//
// The sound processor's envelope generator (ADSR). The two 16-bit registers
// a tone carries select, per phase, linear or exponential steps of
// step << max(0, 11 - shift) every 2^max(0, shift - 11) samples, with the
// exponential increase slowed four times above 0x6000 and the exponential
// decrease scaled by the level. The state machine and step rule are the
// hardware's as psx-spx documents it ("SPU ADSR"); PCSX2 and OpenGOAL
// (game/sound/common/envelope.cpp) run the same. A console fact, the same
// in all four games.

#pragma once

#include <algorithm>
#include <cstdint>

namespace openrac::audio {

enum class EnvelopePhase : std::uint8_t {
    Attack,
    Decay,
    Sustain,
    Release,
    Stopped,
};

class Envelope {
public:
    void set_registers(std::uint16_t adsr1, std::uint16_t adsr2) {
        m_adsr1 = adsr1;
        m_adsr2 = adsr2;
    }

    std::uint16_t adsr1() const { return m_adsr1; }

    std::uint16_t adsr2() const { return m_adsr2; }

    EnvelopePhase phase() const { return m_phase; }

    int level() const { return m_level; }  // 0..0x7fff

    // Key on: the attack from level 0.
    void attack();

    // Key off: the release from the current level.
    void release();

    // The end of a sample that does not repeat: silent at once.
    void stop();

    // One sample.
    void run();

private:
    void update_settings();
    void step();

    std::uint16_t m_adsr1 = 0;
    std::uint16_t m_adsr2 = 0;
    EnvelopePhase m_phase = EnvelopePhase::Stopped;
    int m_level = 0;
    std::uint32_t m_counter = 0;
    int m_shift = 0;
    int m_step = 0;
    // What a sample's step makes of the phase's shift and step, worked out when they change.
    std::uint32_t m_counter_step = 0x80'0000;
    int m_level_step = 0;
    bool m_exponential = false;
    bool m_decrease = false;
    int m_target = 0;
};

inline void Envelope::stop() {
    m_phase = EnvelopePhase::Stopped;
    m_level = 0;
}

inline void Envelope::update_settings() {
    const std::uint32_t r = static_cast<std::uint32_t>(m_adsr2) << 16 | m_adsr1;
    auto bits = [r](unsigned pos, unsigned n) {
        return static_cast<int>((r >> pos) & ((1u << n) - 1));
    };

    // Each phase reads its own fields of the two registers: a different bit layout for attack,
    // decay,
    // sustain and release, so the settings are loaded again whenever the phase changes.
    switch (m_phase) {
        case EnvelopePhase::Attack:
            m_exponential = bits(15, 1) != 0;
            m_decrease = false;
            m_shift = bits(10, 5);
            m_step = 7 - bits(8, 2);
            m_target = 0x7fff;
            break;
        case EnvelopePhase::Decay:
            m_exponential = true;
            m_decrease = true;
            m_shift = bits(4, 4);
            m_step = -8;
            m_target = (bits(0, 4) + 1) << 11;
            break;
        case EnvelopePhase::Sustain: {
            m_exponential = bits(31, 1) != 0;
            m_decrease = bits(30, 1) != 0;
            m_shift = bits(24, 5);
            const int s = bits(22, 2);
            m_step = m_decrease ? -8 + s : 7 - s;
            m_target = 0;
            break;
        }
        case EnvelopePhase::Release:
            m_exponential = bits(21, 1) != 0;
            m_decrease = true;
            m_shift = bits(16, 5);
            m_step = -8;
            m_target = 0;
            break;
        case EnvelopePhase::Stopped:
            break;
    }

    // Above shift 11 the level steps less often than every sample: the counter takes longer to
    // fill. Below it the step is larger, as the hardware's signed 16-bit value.
    m_counter_step = m_shift > 11 ? 0x80'0000u >> (m_shift - 11) : 0x80'0000u;
    m_level_step = static_cast<std::int16_t>(m_step << std::max(0, 11 - m_shift));
}

inline void Envelope::step() {
    std::uint32_t counter_step = m_counter_step;
    int step = m_level_step;

    // Only the exponential mode is bent by the level; the linear mode steps by a constant.
    if (m_exponential) {
        // An exponential rise slows to a quarter of its rate above 0x6000, as the hardware does.
        if (!m_decrease && m_level > 0x6000) {
            counter_step >>= 2;
        }

        // An exponential fall steps in proportion to the current level, so it decays smoothly.
        if (m_decrease) {
            step = (step * m_level) >> 15;
        }
    }

    m_counter += counter_step;

    // The level moves only when the counter has filled; the other samples leave it as it is.
    if (m_counter >= 0x80'0000) {
        m_counter = 0;
        m_level = std::clamp(m_level + step, 0, 0x7fff);
    }
}

inline void Envelope::run() {
    // A stopped envelope stays at level zero and needs no update.
    if (m_phase == EnvelopePhase::Stopped) {
        return;
    }

    step();

    // Sustain has no target: it holds (or slides) until a release, so the phase never advances.
    if (m_phase == EnvelopePhase::Sustain) {
        return;
    }

    const bool reached = m_decrease ? m_level <= m_target : m_level >= m_target;

    // Phase change only once the level has crossed the phase's target, in the direction it moves.
    if (reached) {
        // The next phase after the one that reached its target; sustain and stopped never get here.
        switch (m_phase) {
            case EnvelopePhase::Attack:
                m_phase = EnvelopePhase::Decay;
                break;
            case EnvelopePhase::Decay:
                m_phase = EnvelopePhase::Sustain;
                break;
            case EnvelopePhase::Release:
                m_phase = EnvelopePhase::Stopped;
                break;
            default:
                break;
        }

        update_settings();
    }
}

}  // namespace openrac::audio
