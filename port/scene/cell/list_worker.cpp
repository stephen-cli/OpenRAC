// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#include "scene/cell/list_worker.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <new>

#include <lv2/spu.h>
#include <sys/spu.h>
#include <sys/systime.h>

#include "common/log.h"
#include "scene_programs.h"

namespace openrac::scene::cell {

namespace {

struct Worker {
    sys_spu_group_t group = 0;
    sys_spu_thread_t thread = 0;
    sysSpuImage image{};
    bool started = false;
    std::uint64_t ticks_a_second = 79'800'000;
};

Worker g_worker;
// What the SPU transfers, at whole lines of the cache: a transfer from anywhere but a multiple of
// 16 stops the SPU, and the program with it.
ListQueue g_queue;
// A line of the cache of its own: the SPU writes it.
alignas(128) volatile std::uint32_t g_done[32];

struct FreeBytes {
    void operator()(std::uint8_t* bytes) const {
        ::operator delete[](bytes, std::align_val_t{128});
    }
};

using Room = std::unique_ptr<std::uint8_t, FreeBytes>;

Room aligned_room(std::size_t bytes) {
    return Room(static_cast<std::uint8_t*>(::operator new[](bytes, std::align_val_t{128})));
}

// A job's rooms: the 2D path, the strips' vertices, and the outcome with the log after it.
struct Rooms {
    Room gif, vertices, log;
    std::uint32_t gif_room = 0, vertex_room = 0, log_room = 0;
};

Rooms g_rooms[2];
// What a job's rooms are to hold. A play tick's list is some 130 KB, a thousand vertices and a few
// KB of records; the Gadgetron vendor's, 700 KB.
std::uint32_t g_gif_wanted = 256 * 1024;
std::uint32_t g_vertices_wanted = 4096;
std::uint32_t g_log_wanted = 32 * 1024;
int g_held = -1;         // the set a tick's pictures are drawn from
int g_written = 0;       // the set of the job queued last
bool g_pending = false;  // a job is queued and not yet waited for

// A mobys job's rooms, for a table of `rows`: read whole before the next job is queued.
struct MobyRooms {
    Room mobys, gates, outcome;
    std::uint32_t rows = 0;
};

MobyRooms g_moby_rooms;
bool g_mobys_pending = false;  // a mobys job is queued and not yet waited for

std::uint32_t address(const volatile void* memory) {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(memory));
}

// A job is whole in memory before the count that names it is: the SPU acts on the count alone.
// `count`: the kind's (ListQueue::queued or mobys_queued), which is one more.
void tell(std::uint32_t ListQueue::* count) {
    __asm__ volatile("sync");
    volatile ListQueue& queue = g_queue;
    queue.*count = queue.*count + 1;
    __asm__ volatile("sync");
}

// Whether the SPU has done `queued` jobs of the kind counted at `word` of the done line, within
// `ticks` of the time base.
bool wait(ListDoneWord word, std::uint32_t queued, std::uint64_t ticks) {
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
    g_pending = false;
    g_mobys_pending = false;
}

// What a kind's jobs came to, every 600, in the log: `left` what was left to the PPU of each (a
// list: the whole walk; a table: so many mobys).
struct Report {
    const char* jobs_of;
    const char* left_of;
    ListDoneWord time;
    std::uint32_t jobs = 0;
    std::uint32_t to_ppu = 0;
    std::uint64_t waited = 0;
    std::uint32_t at_work = 0;
};

Report g_report{"lists", "", kListsTime};
Report g_mobys_report{"mobys", " mobys", kMobysTime};

void report(Report& r, std::uint64_t waited, std::uint32_t left) {
    constexpr std::uint32_t kJobsALine = 600;
    ++r.jobs;
    r.waited += waited;
    r.to_ppu += left;
    if (r.jobs < kJobsALine) {
        return;
    }
    const double ticks_a_ms = static_cast<double>(g_worker.ticks_a_second) / 1000.0;
    const std::uint32_t at_work = g_done[r.time];
    log::verbose(
        "{}: {} jobs: ms a job: {:.2f} the SPU at work, {:.2f} waited for; {}{} left to the PPU",
        r.jobs_of,
        r.jobs,
        static_cast<double>(at_work - r.at_work) / ticks_a_ms / r.jobs,
        static_cast<double>(r.waited) / ticks_a_ms / r.jobs,
        r.to_ppu,
        r.left_of
    );
    r.jobs = r.to_ppu = 0;
    r.waited = 0;
    r.at_work = at_work;
}

// The job at work of the kind counted at `word` done, or the SPU given up on.
bool finish_job(ListDoneWord word, std::uint32_t queued) {
    // A list takes the SPU a millisecond or two, a level's mobys less.
    if (wait(word, queued, g_worker.ticks_a_second / 10)) {
        return true;
    }
    log::warn("lists: the SPU did not answer; the PPU walks the display lists and reads the mobys "
              "from now");
    end_thread(false);
    return false;
}

// Waits for a job of the kind counted at `word` that is still at work.
void settle(ListDoneWord word, std::uint32_t queued) {
    if (g_worker.started && g_done[word] != queued) {
        finish_job(word, queued);
    }
}

// A quarter more than `count`, a whole number of `whole`.
std::uint32_t with_margin(std::uint32_t count, std::uint32_t whole) {
    return ((count + count / 4) + whole - 1) / whole * whole;
}

}  // namespace

bool start_list_worker(std::string& why) {
    Worker& w = g_worker;
    if (w.started) {
        return true;
    }
    w.ticks_a_second = sysGetTimebaseFrequency();
    sysSpuInitialize(6, 0);  // refused when the process has done so already: no matter
    s32 result = sysSpuImageImport(&w.image, programs::list_spu, SPU_IMAGE_PROTECT);
    if (result != 0) {
        why = std::format("the SPU program could not be read ({:08x})", static_cast<u32>(result));
        return false;
    }
    static const char kName[] = "openrac-list";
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
    g_queue = ListQueue{};
    g_queue.done = address(&g_done[0]);
    for (std::uint32_t i = 0; i < kListDoneWords; ++i) {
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
    g_pending = false;
    g_mobys_pending = false;
    // A list of no tags: the SPU is there when it has walked it.
    alignas(128) static std::uint8_t first_log[128];
    g_queue.job = ListJob{};
    g_queue.job.log = address(first_log);
    tell(&ListQueue::queued);
    if (!wait(kListsDone, g_queue.queued, 2 * w.ticks_a_second)) {
        why = "the SPU thread does not answer";
        end_thread(false);
        return false;
    }
    return true;
}

void stop_list_worker() {
    if (g_worker.started) {
        end_thread(true);
    }
}

void settle_list() {
    settle(kMobysDone, g_queue.mobys_queued);
    settle(kListsDone, g_queue.queued);
}

bool queue_list(std::span<const std::uint8_t> ram, std::uint32_t chain) {
    settle(kListsDone, g_queue.queued);  // a list never shown: its rooms are given again
    if (!g_worker.started) {
        return false;
    }
    g_written = g_held == 0 ? 1 : 0;
    Rooms& rooms = g_rooms[g_written];
    if (rooms.gif_room < g_gif_wanted) {
        rooms.gif = aligned_room(g_gif_wanted);
        rooms.gif_room = g_gif_wanted;
    }
    if (rooms.vertex_room < g_vertices_wanted) {
        rooms.vertices =
            aligned_room(g_vertices_wanted * sizeof(frontend::display_list::Vertex));
        rooms.vertex_room = g_vertices_wanted;
    }
    if (rooms.log_room < g_log_wanted) {
        rooms.log = aligned_room(sizeof(ListOutcome) + g_log_wanted);
        rooms.log_room = g_log_wanted;
    }
    ListJob job;
    job.ram = address(ram.data());
    job.ram_size = static_cast<std::uint32_t>(ram.size());
    job.chain = chain;
    job.gif = address(rooms.gif.get());
    job.gif_room = rooms.gif_room;
    job.vertices = address(rooms.vertices.get());
    job.vertex_room = rooms.vertex_room;
    job.log = address(rooms.log.get());
    job.log_room = rooms.log_room;
    g_queue.job = job;
    tell(&ListQueue::queued);
    g_pending = true;
    return true;
}

bool wait_list(ListRooms& taken) {
    if (!g_worker.started || !g_pending) {
        return false;
    }
    g_pending = false;
    const std::uint64_t began = __builtin_ppc_get_timebase();
    if (!finish_job(kListsDone, g_queue.queued)) {
        return false;
    }
    const Rooms& rooms = g_rooms[g_written];
    taken.outcome = reinterpret_cast<const ListOutcome*>(rooms.log.get());
    taken.gif = rooms.gif.get();
    taken.vertices =
        reinterpret_cast<const frontend::display_list::Vertex*>(rooms.vertices.get());
    taken.log = rooms.log.get() + sizeof(ListOutcome);
    const ListOutcome& outcome = *taken.outcome;
    if (outcome.result == kListOverflow) {
        g_gif_wanted = std::max(g_gif_wanted, with_margin(outcome.gif_bytes, 128));
        g_vertices_wanted = std::max(g_vertices_wanted, with_margin(outcome.vertex_count, 16));
        g_log_wanted = std::max(g_log_wanted, with_margin(outcome.log_bytes, 128));
    }
    report(g_report, __builtin_ppc_get_timebase() - began, outcome.result == kListWalked ? 0 : 1);
    return true;
}

void hold_list_rooms() {
    g_held = g_written;
}

bool queue_mobys(std::span<const std::uint8_t> ram, std::uint32_t first, std::uint32_t end) {
    settle(kMobysDone, g_queue.mobys_queued);  // a read never taken: its rooms are given again
    // Behind a list still walked (a menu sends its list just before it draws its mobys) the read
    // would be waited for longer than the PPU takes to make it.
    if (!g_worker.started || end <= first || g_done[kListsDone] != g_queue.queued) {
        return false;
    }
    const std::uint32_t rows = (end - first) / kMobyRowBytes;
    MobyRooms& rooms = g_moby_rooms;
    if (rooms.rows < rows) {
        rooms.rows = with_margin(rows, 64);
        rooms.mobys = aligned_room(rooms.rows * sizeof(MobyRecord));
        rooms.gates = aligned_room(rooms.rows * sizeof(GateRecord));
        rooms.outcome = aligned_room(sizeof(MobysOutcome) + rooms.rows * sizeof(MobyLeft));
    }
    MobysJob job;
    job.ram = address(ram.data());
    job.ram_size = static_cast<std::uint32_t>(ram.size());
    job.first = first;
    job.end = end;
    job.mobys = address(rooms.mobys.get());
    job.gates = address(rooms.gates.get());
    job.outcome = address(rooms.outcome.get());
    g_queue.mobys = job;
    tell(&ListQueue::mobys_queued);
    g_mobys_pending = true;
    return true;
}

bool wait_mobys(MobysRead& read) {
    if (!g_worker.started || !g_mobys_pending) {
        return false;
    }
    g_mobys_pending = false;
    const std::uint64_t began = __builtin_ppc_get_timebase();
    if (!finish_job(kMobysDone, g_queue.mobys_queued)) {
        return false;
    }
    const MobyRooms& rooms = g_moby_rooms;
    read.outcome = reinterpret_cast<const MobysOutcome*>(rooms.outcome.get());
    read.mobys = reinterpret_cast<const MobyRecord*>(rooms.mobys.get());
    read.gates = reinterpret_cast<const GateRecord*>(rooms.gates.get());
    read.left = reinterpret_cast<const MobyLeft*>(rooms.outcome.get() + sizeof(MobysOutcome));
    report(g_mobys_report, __builtin_ppc_get_timebase() - began, read.outcome->left);
    return true;
}

}  // namespace openrac::scene::cell
