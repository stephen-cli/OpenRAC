// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "scene/cell/pose_worker.h"

#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <new>

#include <lv2/spu.h>
#include <sys/spu.h>
#include <sys/systime.h>

#include "common/log.h"
#include "scene/moby_pose.h"
#include "pose_programs.h"

namespace openrac::scene::cell {

namespace {

using Matrix = assets::rac1::pose_core::Matrix;

struct Worker {
    sys_spu_group_t group = 0;
    sys_spu_thread_t thread = 0;
    sysSpuImage image{};
    bool started = false;
    std::uint64_t ticks_a_second = 79'800'000;
};

Worker g_worker;
PoseQueue g_queue;
// What the SPU transfers, at whole lines of the cache: a transfer from anywhere but a multiple of
// 16 stops the SPU, and the program with it.
alignas(128) PoseTask g_tasks[kPoseTasks];
alignas(128) std::uint32_t g_outcomes[kPoseTasks];
alignas(128) volatile std::uint32_t g_done[32];  // a line of the cache of its own: the SPU writes it

struct FreeAligned {
    void operator()(Matrix* rooms) const { ::operator delete[](rooms, std::align_val_t{128}); }
};

std::unique_ptr<Matrix, FreeAligned> g_rooms;
std::size_t g_room_matrices = 0;

std::uint32_t address(const volatile void* memory) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(memory));
}

// A job is whole in memory before the count that names it is: the SPU acts on the count alone.
void tell(std::uint32_t queued) {
    __asm__ volatile("sync");
    static_cast<volatile PoseQueue&>(g_queue).queued = queued;
    __asm__ volatile("sync");
}

// Whether the SPU has done every job queued, within `ticks` of the time base.
bool wait(std::uint64_t ticks) {
    const std::uint32_t queued = g_queue.queued;
    const std::uint64_t give_up = __builtin_ppc_get_timebase() + ticks;
    // The wait leaves the core to the render thread: this thread at the low priority of the two.
    __asm__ volatile("or 1,1,1");
    bool answered = true;
    while (g_done[0] != queued) {
        if (__builtin_ppc_get_timebase() > give_up) {
            answered = false;
            break;
        }
    }
    __asm__ volatile("or 2,2,2");
    __asm__ volatile("lwsync");  // the outcomes and palettes are read after the count
    return answered;
}

void end_thread(bool answering);

const std::uint32_t* wait_job();

// A job still queued (a tick prepared and then left out, whose poses were never asked for) done
// before its tasks, rooms or outcomes are given to the next.
void settle() {
    if (g_worker.started && g_done[0] != g_queue.queued) {
        wait_job();
    }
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

// What the jobs came to, every 600 of them, in the log.
struct Report {
    std::uint32_t jobs = 0;
    std::uint32_t tasks = 0;
    std::uint32_t to_ppu = 0;
    std::uint64_t waited = 0;
    std::uint32_t at_work = 0;
};

Report g_report;

void report(std::uint64_t waited) {
    constexpr std::uint32_t kJobsALine = 600;
    Report& r = g_report;
    const std::uint32_t count = g_queue.job.count;
    ++r.jobs;
    r.tasks += count;
    r.waited += waited;
    for (std::uint32_t i = 0; i < count; ++i) {
        r.to_ppu += outcome_kind(g_outcomes[i]) == kPoseElsewhere ? 1 : 0;
    }
    if (r.jobs < kJobsALine) {
        return;
    }
    const double ticks_a_ms = static_cast<double>(g_worker.ticks_a_second) / 1000.0;
    const std::uint32_t at_work = g_done[1];
    log::verbose(
        "poses: {} jobs: ms a job: {:.2f} the SPU at work, {:.2f} waited for; {:.1f} mobys a job, "
        "{} left to the PPU",
        r.jobs,
        static_cast<double>(at_work - r.at_work) / ticks_a_ms / r.jobs,
        static_cast<double>(r.waited) / ticks_a_ms / r.jobs,
        static_cast<double>(r.tasks) / r.jobs,
        r.to_ppu
    );
    r = Report{};
    r.at_work = at_work;
}

const std::uint32_t* wait_job() {
    if (!g_worker.started) {
        return nullptr;
    }
    const std::uint64_t began = __builtin_ppc_get_timebase();
    // A tick's poses take the SPU about a millisecond.
    if (wait(g_worker.ticks_a_second / 10)) {
        report(__builtin_ppc_get_timebase() - began);
        return g_outcomes;
    }
    log::warn("poses: the SPU did not answer; the mobys are posed on the PPU");
    end_thread(false);
    return nullptr;
}

}  // namespace

bool start_pose_worker(std::string& why) {
    Worker& w = g_worker;
    if (w.started) {
        return true;
    }
    w.ticks_a_second = sysGetTimebaseFrequency();
    sysSpuInitialize(6, 0);  // refused when the process has done so already: no matter
    s32 result = sysSpuImageImport(&w.image, programs::poses_spu, SPU_IMAGE_PROTECT);
    if (result != 0) {
        why = std::format("the SPU program could not be read ({:08x})", static_cast<u32>(result));
        return false;
    }
    static const char kName[] = "openrac-poses";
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
    g_queue = PoseQueue{};
    g_queue.done = address(&g_done[0]);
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
    g_queue.job = PoseJob{};
    tell(g_queue.queued + 1);
    if (!wait(2 * w.ticks_a_second)) {
        why = "the SPU thread does not answer";
        end_thread(false);
        return false;
    }
    return true;
}

void stop_pose_worker() {
    if (g_worker.started) {
        end_thread(true);
    }
}

bool pose_worker_running() {
    return g_worker.started;
}

PoseTask* pose_tasks() {
    settle();
    return g_tasks;
}

Matrix* pose_rooms(std::size_t matrices) {
    settle();
    if (matrices > g_room_matrices) {
        // Grown by half again, so a tick a little busier than the last takes no new memory.
        const std::size_t room = matrices + matrices / 2;
        g_rooms.reset(static_cast<Matrix*>(
            ::operator new[](room * sizeof(Matrix), std::align_val_t{128})
        ));
        g_room_matrices = room;
    }
    return g_rooms.get();
}

bool queue_poses(std::uint32_t count, std::span<const std::uint8_t> ram) {
    settle();
    if (!g_worker.started || count > kPoseTasks) {
        return false;
    }
    PoseJob job;
    job.tasks = address(g_tasks);
    job.count = count;
    job.outcomes = address(g_outcomes);
    job.ram = address(ram.data());
    job.ram_size = static_cast<std::uint32_t>(ram.size());
    job.anim_fields = moby_anim_fields();
    g_queue.job = job;
    tell(g_queue.queued + 1);
    return true;
}

const std::uint32_t* wait_poses() {
    return wait_job();
}

std::uint32_t pose_time() {
    return g_done[1];
}

}  // namespace openrac::scene::cell
