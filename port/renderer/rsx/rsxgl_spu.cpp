// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "renderer/rsx/rsxgl_spu.h"

#include <cstring>
#include <format>

#include <lv2/spu.h>
#include <sys/spu.h>
#include <sys/systime.h>

#include "common/log.h"
#include "rsx_programs.h"

namespace openrac::rsxgl::spu {

namespace {

struct Worker {
    sys_spu_group_t group = 0;
    sys_spu_thread_t thread = 0;
    sysSpuImage image{};
    bool started = false;
    bool answering = false;
    u64 ticks_a_second = 79'800'000;
};

Worker g_worker;
alignas(128) SpuQueue g_queue;
alignas(128) SpuJob g_jobs[kSpuJobs];
alignas(128) volatile u32 g_done[32];  // a line of the cache of its own: the SPU writes it
alignas(128) SpuStream g_streams[kSpuStreamBuckets][kSpuStreamsABucket];

u32 address(const void* memory) {
    return static_cast<u32>(reinterpret_cast<std::uintptr_t>(memory));
}

// A job is whole in memory before the count that names it is: the SPU acts on the count alone.
void tell(u32 queued) {
    __asm__ volatile("sync");
    static_cast<volatile SpuQueue&>(g_queue).queued = queued;
    __asm__ volatile("sync");
}

}  // namespace

bool start(std::string& why) {
    Worker& w = g_worker;
    w.ticks_a_second = sysGetTimebaseFrequency();
    sysSpuInitialize(6, 0);  // refused when the process has done so already: no matter
    s32 result = sysSpuImageImport(&w.image, programs::instances_spu, SPU_IMAGE_PROTECT);
    if (result != 0) {
        why = std::format("the SPU program could not be read ({:08x})", static_cast<u32>(result));
        return false;
    }
    static const char kName[] = "openrac-rsx";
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
    std::memset(&g_queue, 0, sizeof g_queue);
    g_queue.jobs = address(&g_jobs[0]);
    g_queue.done = address(const_cast<u32*>(&g_done[0]));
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
    w.answering = true;
    // A job with nothing in it: the SPU is there when it has done it.
    SpuJob& nothing = next();
    std::memset(&nothing, 0, sizeof nothing);
    queue();
    if (!wait()) {
        why = "the SPU thread does not answer";
        stop();
        return false;
    }
    return true;
}

void stop() {
    Worker& w = g_worker;
    if (!w.started) {
        return;
    }
    if (w.answering) {
        g_queue.quit = 1;
        tell(g_queue.queued);
    } else {
        sysSpuThreadGroupTerminate(w.group, 0);
    }
    u32 cause = 0;
    u32 status = 0;
    sysSpuThreadGroupJoin(w.group, &cause, &status);
    sysSpuThreadGroupDestroy(w.group);
    sysSpuImageClose(&w.image);
    w.started = w.answering = false;
}

bool running() {
    return g_worker.answering;
}

SpuJob& next() {
    return g_jobs[g_queue.queued % kSpuJobs];
}

u32 queued() {
    return g_queue.queued;
}

SpuJob& job(u32 number) {
    return g_jobs[number % kSpuJobs];
}

void queue() {
    tell(g_queue.queued + 1);
}

u32 done() {
    return g_done[0];
}

u32 at_work() {
    return g_done[1];
}

bool wait() {
    return wait_for(g_queue.queued);
}

bool wait_for(u32 jobs) {
    Worker& w = g_worker;
    if (!w.answering) {
        return false;
    }
    const auto behind = [jobs] {
        return static_cast<std::int32_t>(g_done[0] - jobs) < 0;
    };
    if (!behind()) {
        return true;
    }
    const u64 give_up = __builtin_ppc_get_timebase() + 2 * w.ticks_a_second;
    // The wait leaves the core to the game's thread: this thread at the low priority of the two.
    __asm__ volatile("or 1,1,1");
    while (behind()) {
        if (__builtin_ppc_get_timebase() > give_up) {
            __asm__ volatile("or 2,2,2");
            log::warn("rsxgl: the SPU did not answer; the layer writes its commands itself");
            w.answering = false;
            return false;
        }
    }
    __asm__ volatile("or 2,2,2");
    return true;
}

SpuStream (*streams())[kSpuStreamsABucket] {
    return g_streams;
}

}  // namespace openrac::rsxgl::spu
