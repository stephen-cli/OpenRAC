// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "audio/cell/voice_worker.h"

#include <cstdint>
#include <cstring>
#include <format>

#include <lv2/spu.h>
#include <sys/spu.h>
#include <sys/systime.h>

#include "audio/cell/voice_job.h"
#include "audio/spu.h"
#include "cell_programs.h"
#include "common/log.h"

namespace openrac::audio::cell {

namespace {

struct Worker {
    sys_spu_group_t group = 0;
    sys_spu_thread_t thread = 0;
    sysSpuImage image{};
    bool started = false;
    std::uint64_t ticks_a_second = 79'800'000;
};

Worker g_worker;
VoiceQueue g_queue;
// What the SPU transfers, at whole lines of the cache whatever the mixer's own memory is at: a
// transfer from anywhere but a multiple of 16 stops the SPU, and the program with it.
alignas(128) JobVoice g_voices[kJobVoices];
alignas(128) int g_sums[kJobSums][kJobFrames];
alignas(128) volatile std::uint32_t g_done[32];  // a line of the cache of its own: the SPU writes it

std::uint32_t address(const void* memory) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(memory));
}

// A job is whole in memory before the count that names it is: the SPU acts on the count alone.
void tell(std::uint32_t queued) {
    __asm__ volatile("sync");
    static_cast<volatile VoiceQueue&>(g_queue).queued = queued;
    __asm__ volatile("sync");
}

// Whether the SPU has done every job queued, within `ticks` of the time base.
bool wait(std::uint64_t ticks) {
    const std::uint32_t queued = g_queue.queued;
    const std::uint64_t give_up = __builtin_ppc_get_timebase() + ticks;
    // The wait leaves the core to the game's threads: this thread at the low priority of the two.
    __asm__ volatile("or 1,1,1");
    bool answered = true;
    while (g_done[0] != queued) {
        if (__builtin_ppc_get_timebase() > give_up) {
            answered = false;
            break;
        }
    }
    __asm__ volatile("or 2,2,2");
    return answered;
}

void end_thread(bool answering) {
    Worker& w = g_worker;
    if (answering) {
        g_queue.quit = 1;
        __asm__ volatile("sync");
    } else {
        sysSpuThreadGroupTerminate(w.group, 0);
    }
    u32 cause = 0;
    u32 status = 0;
    sysSpuThreadGroupJoin(w.group, &cause, &status);
    sysSpuThreadGroupDestroy(w.group);
    sysSpuImageClose(&w.image);
    w.started = false;
}

bool play(JobVoice* voices, std::uint32_t count, std::uint32_t frames, int (*sums)[kJobFrames]) {
    if (!g_worker.started) {
        return false;
    }
    if (count > kJobVoices || frames > kJobFrames) {
        return false;
    }
    std::memcpy(g_voices, voices, count * sizeof g_voices[0]);
    g_queue.job = VoiceJob{address(g_voices), count, frames, address(g_sums)};
    tell(g_queue.queued + 1);
    // A stretch takes the SPU a fraction of a millisecond.
    if (wait(g_worker.ticks_a_second / 4)) {
        std::memcpy(voices, g_voices, count * sizeof g_voices[0]);
        std::memcpy(sums, g_sums, sizeof g_sums);
        return true;
    }
    log::warn("sound: the voices' SPU did not answer; the mixer plays its voices itself");
    VoiceMixer::set_helper(nullptr);
    end_thread(false);
    return false;
}

}  // namespace

bool start_voice_worker(std::string& why) {
    Worker& w = g_worker;
    if (w.started) {
        return true;
    }
    w.ticks_a_second = sysGetTimebaseFrequency();
    sysSpuInitialize(6, 0);  // refused when the process has done so already: no matter
    s32 result = sysSpuImageImport(&w.image, programs::voices_spu, SPU_IMAGE_PROTECT);
    if (result != 0) {
        why = std::format("the SPU program could not be read ({:08x})", static_cast<u32>(result));
        return false;
    }
    static const char kName[] = "openrac-voices";
    sysSpuThreadGroupAttribute group_attributes;
    std::memset(&group_attributes, 0, sizeof group_attributes);
    group_attributes.name = kName;
    group_attributes.nsize = sizeof kName;
    result = sysSpuThreadGroupCreate(&w.group, 1, 100, &group_attributes);
    if (result != 0) {
        why = std::format("no SPU thread group ({:08x})", static_cast<u32>(result));
        sysSpuImageClose(&w.image);
        return false;
    }
    sysSpuThreadAttribute attributes;
    std::memset(&attributes, 0, sizeof attributes);
    attributes.name = kName;
    attributes.nsize = sizeof kName;
    attributes.option = SPU_THREAD_ATTR_NONE;
    g_queue = VoiceQueue{};
    g_queue.done = address(const_cast<std::uint32_t*>(&g_done[0]));
    g_done[0] = 0;
    sysSpuThreadArgument arguments = {address(&g_queue), 0, 0, 0};
    result = sysSpuThreadInitialize(&w.thread, w.group, 0, &w.image, &attributes, &arguments);
    if (result == 0) {
        result = sysSpuThreadGroupStart(w.group);
    }
    if (result != 0) {
        why = std::format("no SPU thread ({:08x})", static_cast<u32>(result));
        sysSpuThreadGroupDestroy(w.group);
        sysSpuImageClose(&w.image);
        return false;
    }
    w.started = true;
    // A job with nothing in it: the SPU is there when it has done it.
    g_queue.job = VoiceJob{};
    tell(g_queue.queued + 1);
    if (!wait(2 * w.ticks_a_second)) {
        why = "the SPU thread does not answer";
        end_thread(false);
        return false;
    }
    VoiceMixer::set_helper(&play);
    return true;
}

void stop_voice_worker() {
    VoiceMixer::set_helper(nullptr);
    if (g_worker.started) {
        end_thread(true);
    }
}

}  // namespace openrac::audio::cell
