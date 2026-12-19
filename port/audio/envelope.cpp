// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Adapted from ReRAC (https://github.com/re-rac/rerac), crates/rc-game/src/audio.rs:
// ISC License, Copyright (c) 2026 ReRAC contributors.
//
// The ADSR envelope (envelope.h).

#include "audio/envelope.h"

#include <algorithm>

namespace openrac::audio {

void Envelope::attack() {
    m_phase = EnvelopePhase::Attack;
    m_level = 0;
    m_counter = 0;
    update_settings();
}

void Envelope::release() {
    // A voice that has already stopped has nothing to release, and must not restart a counter.
    if (m_phase == EnvelopePhase::Stopped) {
        return;
    }

    m_phase = EnvelopePhase::Release;
    m_counter = 0;
    update_settings();
}

}  // namespace openrac::audio
