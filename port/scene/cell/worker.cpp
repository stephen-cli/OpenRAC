// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "scene/cell/worker.h"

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
#include "scene_programs.h"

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
Queue g_queue;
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
void tell(volatile std::uint32_t& count, std::uint32_t queued) {
    __asm__ volatile("sync");
    count = queued;
    __asm__ volatile("sync");
}

// Whether the SPU has done `queued` jobs of the kind whose count is done word `word`, within
// `ticks` of the time base.
bool wait(DoneWord word, std::uint32_t queued, std::uint64_t ticks) {
    const std::uint64_t give_up = __builtin_ppc_get_timebase() + ticks;
    // The wait leaves the core to the render thread: this thread at the low priority of the two.
    __asm__ volatile("or 1,1,1");
    bool answered = true;
    while (g_done[word] != queued) {
        if (__builtin_ppc_get_timebase() > give_up) {
            answered = false;
            break;
        }
    }
    __asm__ volatile("or 2,2,2");
    __asm__ volatile("lwsync");  // what the job wrote is read after the count
    return answered;
}

volatile std::uint32_t& poses_count() {
    return static_cast<volatile Queue&>(g_queue).poses_queued;
}

volatile std::uint32_t& shrubs_count() {
    return static_cast<volatile Queue&>(g_queue).shrubs_queued;
}

void end_thread(bool answering);

const std::uint32_t* wait_job();

// The shrubs' records, at multiples of 128 bytes; their room in records.
struct FreeRecords {
    void operator()(ShrubRecord* records) const {
        ::operator delete[](records, std::align_val_t{128});
    }
};

std::unique_ptr<ShrubRecord, FreeRecords> g_shrub_records;
std::uint32_t g_shrub_room = 0;
bool g_shrubs_pending = false;

alignas(128) std::uint8_t g_blend_texels[kBlendTexels * 4];
bool g_blend_pending = false;

volatile std::uint32_t& blends_count() {
    return static_cast<volatile Queue&>(g_queue).blends_queued;
}

void settle_shrubs();

// A pose job still queued (a tick prepared and then left out, whose poses were never asked for)
// done before its tasks, rooms or outcomes are given to the next.
void settle() {
    if (g_worker.started && g_done[kPosesDone] != g_queue.poses_queued) {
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
    g_shrubs_pending = false;
    g_blend_pending = false;
}

// What the jobs came to, every 600 of a kind, in the log.
struct Report {
    std::uint32_t jobs = 0;
    std::uint32_t tasks = 0;
    std::uint32_t to_ppu = 0;
    std::uint64_t waited = 0;
    std::uint32_t at_work = 0;
};

constexpr std::uint32_t kJobsALine = 600;

Report g_report;
Report g_shrub_report;
Report g_blend_report;

double ticks_a_ms() {
    return static_cast<double>(g_worker.ticks_a_second) / 1000.0;
}

void report(std::uint64_t waited) {
    Report& r = g_report;
    const std::uint32_t count = g_queue.poses.count;
    ++r.jobs;
    r.tasks += count;
    r.waited += waited;
    for (std::uint32_t i = 0; i < count; ++i) {
        r.to_ppu += outcome_kind(g_outcomes[i]) == kPoseElsewhere ? 1 : 0;
    }
    if (r.jobs < kJobsALine) {
        return;
    }
    const std::uint32_t at_work = g_done[kPosesTime];
    log::verbose(
        "poses: {} jobs: ms a job: {:.2f} the SPU at work, {:.2f} waited for; {:.1f} mobys a job, "
        "{} left to the PPU",
        r.jobs,
        static_cast<double>(at_work - r.at_work) / ticks_a_ms() / r.jobs,
        static_cast<double>(r.waited) / ticks_a_ms() / r.jobs,
        static_cast<double>(r.tasks) / r.jobs,
        r.to_ppu
    );
    r = Report{};
    r.at_work = at_work;
}

void report_shrubs(std::uint64_t waited, std::uint32_t records) {
    Report& r = g_shrub_report;
    ++r.jobs;
    r.waited += waited;
    r.tasks += records < kShrubsOverflow ? records : 0;
    r.to_ppu += records < kShrubsOverflow ? 0 : 1;
    if (r.jobs < kJobsALine) {
        return;
    }
    const std::uint32_t at_work = g_done[kShrubsTime];
    log::verbose(
        "shrubs: {} jobs: ms a job: {:.2f} the SPU at work, {:.2f} waited for; {:.1f} drawn a "
        "job, {} left to the PPU",
        r.jobs,
        static_cast<double>(at_work - r.at_work) / ticks_a_ms() / r.jobs,
        static_cast<double>(r.waited) / ticks_a_ms() / r.jobs,
        static_cast<double>(r.tasks) / r.jobs,
        r.to_ppu
    );
    r = Report{};
    r.at_work = at_work;
}

void report_blend(std::uint64_t waited) {
    Report& r = g_blend_report;
    ++r.jobs;
    r.waited += waited;
    if (r.jobs < kJobsALine) {
        return;
    }
    const std::uint32_t at_work = g_done[kBlendsTime];
    log::verbose(
        "blends: {} jobs: ms a job: {:.2f} the SPU at work, {:.2f} waited for; {} left to the PPU",
        r.jobs,
        static_cast<double>(at_work - r.at_work) / ticks_a_ms() / r.jobs,
        static_cast<double>(r.waited) / ticks_a_ms() / r.jobs,
        r.to_ppu
    );
    r = Report{};
    r.at_work = at_work;
}

// The SPU did not answer: it is given no more.
void give_up(const char* what) {
    log::warn("{}: the SPU did not answer; the PPU does the scene's SPU work from now", what);
    end_thread(false);
}

const std::uint32_t* wait_job() {
    if (!g_worker.started) {
        return nullptr;
    }
    const std::uint64_t began = __builtin_ppc_get_timebase();
    // A tick's poses take the SPU about a millisecond, after a shrub job queued before them.
    if (wait(kPosesDone, g_queue.poses_queued, g_worker.ticks_a_second / 10)) {
        report(__builtin_ppc_get_timebase() - began);
        return g_outcomes;
    }
    give_up("poses");
    return nullptr;
}

// A shrub job queued and never waited for (a tick not drawn) done before its room is given again.
void settle_shrubs() {
    if (g_worker.started && g_shrubs_pending) {
        const ShrubRecord* records = nullptr;
        std::uint32_t count = 0;
        wait_shrubs(records, count);
    }
}

}  // namespace

bool start_worker(std::string& why) {
    Worker& w = g_worker;
    if (w.started) {
        return true;
    }
    w.ticks_a_second = sysGetTimebaseFrequency();
    sysSpuInitialize(6, 0);  // refused when the process has done so already: no matter
    s32 result = sysSpuImageImport(&w.image, programs::scene_spu, SPU_IMAGE_PROTECT);
    if (result != 0) {
        why = std::format("the SPU program could not be read ({:08x})", static_cast<u32>(result));
        return false;
    }
    static const char kName[] = "openrac-scene";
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
    g_queue = Queue{};
    g_queue.done = address(&g_done[0]);
    for (std::uint32_t i = 0; i < kDoneWords; ++i) {
        g_done[i] = 0;
    }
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
    // A pose job with nothing in it: the SPU is there when it has done it.
    g_queue.poses = PoseJob{};
    tell(poses_count(), g_queue.poses_queued + 1);
    if (!wait(kPosesDone, g_queue.poses_queued, 2 * w.ticks_a_second)) {
        why = "the SPU thread does not answer";
        end_thread(false);
        return false;
    }
    return true;
}

void stop_worker() {
    if (g_worker.started) {
        end_thread(true);
    }
}

bool worker_running() {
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
    g_queue.poses = job;
    tell(poses_count(), g_queue.poses_queued + 1);
    return true;
}

const std::uint32_t* wait_poses() {
    return wait_job();
}

std::uint32_t pose_time() {
    return g_done[kPosesTime];
}

bool queue_shrubs(
    std::span<const std::uint8_t> ram, std::uint32_t moby_end, std::uint32_t class_table,
    const std::uint32_t* view, std::uint32_t instances
) {
    settle_shrubs();
    if (!g_worker.started) {
        return false;
    }
    if (instances > g_shrub_room) {
        // Room for every instance of the level: none is drawn twice.
        g_shrub_records.reset(static_cast<ShrubRecord*>(
            ::operator new[](instances * sizeof(ShrubRecord), std::align_val_t{128})
        ));
        g_shrub_room = instances;
    }
    ShrubJob job;
    job.ram = address(ram.data());
    job.ram_size = static_cast<std::uint32_t>(ram.size());
    job.moby_end = moby_end;
    job.class_table = class_table;
    job.records = address(g_shrub_records.get());
    job.room = g_shrub_room;
    for (std::uint32_t i = 0; i + 1 < kShrubViewWords; ++i) {
        job.view[i] = view[i];
    }
    g_queue.shrubs = job;
    tell(shrubs_count(), g_queue.shrubs_queued + 1);
    g_shrubs_pending = true;
    return true;
}

bool shrubs_pending() {
    return g_worker.started && g_shrubs_pending;
}

bool wait_shrubs(const ShrubRecord*& records, std::uint32_t& count) {
    if (!shrubs_pending()) {
        return false;
    }
    g_shrubs_pending = false;
    const std::uint64_t began = __builtin_ppc_get_timebase();
    // A tick's shrubs take the SPU well under a millisecond, after a pose job queued before them.
    if (!wait(kShrubsDone, g_queue.shrubs_queued, g_worker.ticks_a_second / 10)) {
        give_up("shrubs");
        return false;
    }
    records = g_shrub_records.get();
    count = g_done[kShrubRecords];
    report_shrubs(__builtin_ppc_get_timebase() - began, count);
    return true;
}

bool queue_blend(
    std::span<const std::uint8_t> ram, std::uint32_t indices_a, std::uint32_t palette,
    std::uint32_t indices_b, std::uint32_t count, float t
) {
    if (!g_worker.started || count > kBlendTexels) {
        return false;
    }
    if (g_blend_pending) {
        wait_blend();  // its texels are the caller's to have taken already
    }
    if (!g_worker.started) {
        return false;
    }
    BlendJob job;
    job.ram = address(ram.data());
    job.ram_size = static_cast<std::uint32_t>(ram.size());
    job.indices_a = indices_a;
    job.palette = palette;
    job.indices_b = indices_b;
    job.count = count;
    std::memcpy(&job.t_bits, &t, sizeof t);
    job.texels = address(g_blend_texels);
    g_queue.blend = job;
    tell(blends_count(), g_queue.blends_queued + 1);
    g_blend_pending = true;
    return true;
}

bool blend_pending() {
    return g_worker.started && g_blend_pending;
}

const std::uint8_t* wait_blend() {
    if (!blend_pending()) {
        return nullptr;
    }
    g_blend_pending = false;
    const std::uint64_t began = __builtin_ppc_get_timebase();
    // A blend takes the SPU a tenth of a millisecond, after a shrub job queued before it.
    if (!wait(kBlendsDone, g_queue.blends_queued, g_worker.ticks_a_second / 10)) {
        give_up("blends");
        return nullptr;
    }
    report_blend(__builtin_ppc_get_timebase() - began);
    if (g_done[kBlendWritten] == 0) {
        ++g_blend_report.to_ppu;
        return nullptr;
    }
    return g_blend_texels;
}

}  // namespace openrac::scene::cell
