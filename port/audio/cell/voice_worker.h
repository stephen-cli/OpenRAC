// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The mixer's side of the voices' SPU (voice_job.h), on a PlayStation 3: the SPU thread that
// runs voices.cpp, and the mixer's helper (VoiceMixer::set_helper) that hands it a stretch and
// waits for it. The wait is within the mix: nothing is heard later for it.
//
// Without the SPU (it could not be started, or stopped answering) the mixer plays its voices
// itself, as it does everywhere else.

#pragma once

#include <string>

namespace openrac::audio::cell {

// Starts the SPU thread and makes it the mixer's helper. False, with why, when there is no SPU
// thread to be had.
bool start_voice_worker(std::string& why);

// Takes the helper from the mixer and ends the SPU thread. No mix is running.
void stop_voice_worker();

}  // namespace openrac::audio::cell
