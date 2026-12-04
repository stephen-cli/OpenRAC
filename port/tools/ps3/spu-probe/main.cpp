// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The SPU probe's PPU program (README.md): starts one SPU thread with spu.c's program, gives it
// work and times it, beside the same work on the PPU. No wait is without an end: an SPU that does
// not answer within five seconds ends the probe.

#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <malloc.h>

#include <lv2/process.h>
#include <lv2/spu.h>
#include <ppu-types.h>
#include <sys/spu.h>
#include <sys/systime.h>

extern "C" {
#include "probe.h"
}

extern "C" const u8 spu_probe_elf[];

namespace {

FILE* g_report = nullptr;

void say(const char* format, ...) {
    char line[512];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(line, sizeof line, format, arguments);
    va_end(arguments);
    std::printf("spu-probe: %s\n", line);
    std::fflush(stdout);
    if (g_report != nullptr) {
        std::fprintf(g_report, "%s\n", line);
        std::fflush(g_report);
    }
}

double g_ticks_a_ms = 79800.0;

double ms(u64 ticks) {
    return static_cast<double>(ticks) / g_ticks_a_ms;
}

alignas(128) Work g_work;
alignas(128) volatile u32 g_done[4];
sys_spu_thread_t g_thread = 0;
bool g_polled = false;
bool g_lost = false;

// Gives the SPU the work in g_work and waits for it; the ticks it took, 0 when it never answered.
u64 run(u32 command) {
    if (g_lost) {
        return 0;
    }
    g_work.command = command;
    const u32 round = g_work.round + 1;
    const u64 began = __builtin_ppc_get_timebase();
    static_cast<volatile Work&>(g_work).round = round;
    __asm__ volatile("sync");
    if (!g_polled) {
        sysSpuThreadWriteSignal(g_thread, 0, 1);
    }
    const u64 give_up = began + static_cast<u64>(5000.0 * g_ticks_a_ms);
    while (g_done[0] != round) {
        if (__builtin_ppc_get_timebase() > give_up) {
            say("FAILED: no answer to command %u within 5 s", static_cast<unsigned>(command));
            g_lost = true;
            return 0;
        }
    }
    const u64 took = __builtin_ppc_get_timebase() - began;
    if (command == kPoll) {
        g_polled = true;
    } else if (command == kSignal) {
        g_polled = false;
    }
    return took;
}

u32 g_seed = 12345;

float number() {
    g_seed = g_seed * 1664525u + 1013904223u;
    return static_cast<float>(static_cast<int>(g_seed >> 8 & 0xFFFF) - 32768) / 257.0f;
}

void* lines(std::size_t bytes) {
    void* memory = memalign(128, (bytes + 127) & ~std::size_t{127});
    if (memory == nullptr) {
        say("FAILED: no memory for %u bytes", static_cast<unsigned>(bytes));
        std::exit(1);
    }
    std::memset(memory, 0, bytes);
    return memory;
}

u32 address(const void* memory) {
    return static_cast<u32>(reinterpret_cast<std::uintptr_t>(memory));
}

// How far apart two runs of floats are, a record of `group` floats at a time: how many floats
// differ at all, and the largest difference against the largest number of its record (a sum of
// large terms that comes out near nothing is no measure).
struct Apart {
    u32 floats = 0;
    double most = 0.0;
};

void compare(const float* a, const float* b, std::size_t count, std::size_t group, Apart& apart) {
    for (std::size_t first = 0; first < count; first += group) {
        double size = 1e-6;
        for (std::size_t i = first; i < first + group; ++i) {
            size = std::fmax(size, std::fabs(static_cast<double>(a[i])));
        }
        for (std::size_t i = first; i < first + group; ++i) {
            if (std::memcmp(&a[i], &b[i], 4) != 0) {
                ++apart.floats;
                apart.most =
                    std::fmax(apart.most, std::fabs(static_cast<double>(a[i]) - b[i]) / size);
            }
        }
    }
}

void there_and_back(const char* how) {
    constexpr u32 kRounds = 2000;
    u64 sum = 0;
    u64 most = 0;
    for (u32 i = 0; i < kRounds && !g_lost; ++i) {
        const u64 took = run(kNothing);
        sum += took;
        most = took > most ? took : most;
    }
    say("there and back, %s: %.1f us on average, %.1f us at most", how, 1000.0 * ms(sum) / kRounds,
        1000.0 * ms(most));
}

void reads() {
    constexpr u32 kSpan = 32u << 20;
    auto* memory = static_cast<unsigned char*>(lines(kSpan));
    for (u32 at = 0; at < kSpan; at += 4096) {
        memory[at] = static_cast<unsigned char>(at >> 12);
    }
    const struct {
        u32 size;
        u32 span;
        const char* where;
    } kinds[] = {
        {16, 64u << 10, "within 64 KB"},
        {16, kSpan, "across 32 MB"},
        {128, kSpan, "across 32 MB"},
        {1024, kSpan, "across 32 MB"},
    };
    for (const auto& kind : kinds) {
        constexpr u32 kCount = 20000;
        g_work.count = kCount;
        g_work.size = kind.size;
        g_work.span = kind.span - 4096;
        g_work.in = address(memory);
        const u64 took = run(kSmallGets);
        say("a read of %u bytes %s, waited for: %.2f us", static_cast<unsigned>(kind.size),
            kind.where, 1000.0 * ms(took) / kCount);
    }
    g_work.count = 16u << 20;
    g_work.in = address(memory);
    const u64 took = run(kBulkGet);
    say("16 MB read 16 KB at a time: %.1f ms, %.0f MB a second", ms(took), 16000.0 / ms(took));
    std::free(memory);
}

[[gnu::noinline]] void instance_reference(
    const float weights[5][4], const float* model, u32 index, float* out
) {
    float sums[5][4];
    for (int row = 0; row < 5; ++row) {
        for (int column = 0; column < 4; ++column) {
            float sum = weights[row][0] * model[column * 4] + weights[row][1] * model[column * 4 + 1];
            sum += weights[row][2] * model[column * 4 + 2];
            sum += weights[row][3] * model[column * 4 + 3];
            sums[row][column] = sum;
        }
    }
    for (int column = 0; column < 4; ++column) {
        sums[4][column] *= -1024.0f;
    }
    std::memcpy(out, sums, sizeof sums);
    std::memcpy(out + 20, model + 16, 16);
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column) {
            out[24 + row * 4 + column] = model[column * 4 + row];
        }
    }
    out[27] = 0.0f;
    out[31] = 1.0f;
    out[35] = static_cast<float>(index & 1);
}

void instances() {
    constexpr u32 kCount = 4096;
    constexpr u32 kPasses = 40;
    auto* models = static_cast<unsigned char*>(lines(kCount * kInstanceStride + 256));
    auto* commands = static_cast<unsigned char*>(lines(kCount * kInstanceCommands + 256));
    auto* expected = static_cast<float*>(lines(kCount * 36 * 4));
    auto* splatted = static_cast<float*>(lines(320));
    float weights[5][4];
    for (int row = 0; row < 5; ++row) {
        for (int k = 0; k < 4; ++k) {
            weights[row][k] = number();
            for (int lane = 0; lane < 4; ++lane) {
                splatted[(row * 4 + k) * 4 + lane] = weights[row][k];
            }
        }
    }
    for (u32 at = 0; at < kCount * kInstanceStride; at += 4) {
        const float value = number();
        std::memcpy(models + at, &value, 4);
    }
    const auto model_of = [models](u32 i) {
        return reinterpret_cast<const float*>(models + i * kInstanceStride);
    };
    const u64 began = __builtin_ppc_get_timebase();
    for (u32 pass = 0; pass < kPasses; ++pass) {
        for (u32 i = 0; i < kCount; ++i) {
            instance_reference(weights, model_of(i), i, expected + i * 36);
        }
    }
    const u64 on_ppu = __builtin_ppc_get_timebase() - began;
    g_work.count = kCount;
    g_work.in = address(models);
    g_work.out = address(commands);
    g_work.weights = address(splatted);
    u64 on_spu = 0;
    for (u32 pass = 0; pass < kPasses; ++pass) {
        on_spu += run(kInstances);
    }
    Apart apart;
    u32 headers_wrong = 0;
    for (u32 i = 0; i < kCount; ++i) {
        const unsigned char* record = commands + i * kInstanceCommands;
        u32 words[4];
        std::memcpy(words, record, 16);
        headers_wrong += words[2] != 0x00841efc || words[3] != i ? 1 : 0;
        compare(expected + i * 36, reinterpret_cast<const float*>(record + 16), 36, 36, apart);
    }
    say("%u instances' constants: %.3f ms scalar on the PPU alone, %.3f ms on one SPU with its "
        "reads and writes",
        static_cast<unsigned>(kCount), ms(on_ppu) / kPasses, ms(on_spu) / kPasses);
    say("  the SPU's numbers: %u of %u floats differ, by %.2e of its record at most; %u records "
        "wrong",
        static_cast<unsigned>(apart.floats), static_cast<unsigned>(kCount * 36), apart.most,
        static_cast<unsigned>(headers_wrong));
    std::free(models);
    std::free(commands);
    std::free(expected);
    std::free(splatted);
}

void poses() {
    constexpr u32 kMobys = 150;
    constexpr u32 kJoints = 20;
    constexpr u32 kPasses = 40;
    auto* headers = static_cast<PoseHeader*>(lines(kMobys * sizeof(PoseHeader)));
    auto* joints = static_cast<JointIn*>(lines(kMobys * kJoints * sizeof(JointIn)));
    auto* from_spu = static_cast<float*>(lines(kMobys * kJoints * 64));
    auto* from_ppu = static_cast<float*>(lines(kMobys * kJoints * 64));
    for (u32 m = 0; m < kMobys; ++m) {
        headers[m].joints = kJoints;
        headers[m].in = address(joints + m * kJoints);
        headers[m].out = address(from_spu + m * kJoints * 16);
        headers[m].t = static_cast<float>(m % 10) / 10.0f;
        for (u32 j = 0; j < kJoints; ++j) {
            JointIn& joint = joints[m * kJoints + j];
            for (int k = 0; k < 4; ++k) {
                joint.key_a[k] = static_cast<int16_t>(number() * 120.0f);
                joint.key_b[k] = static_cast<int16_t>(number() * 120.0f);
            }
            for (int k = 0; k < 3; ++k) {
                joint.rest[k] = number();
            }
            joint.parent = j == 0 ? -1 : static_cast<int32_t>((g_seed >> 12) % j);
            for (int row = 0; row < 4; ++row) {
                for (int k = 0; k < 4; ++k) {
                    joint.bind[row][k] = number() / 64.0f;
                }
            }
        }
    }
    static float room[kMostJoints][4][3];
    const u64 began = __builtin_ppc_get_timebase();
    for (u32 pass = 0; pass < kPasses; ++pass) {
        for (u32 m = 0; m < kMobys; ++m) {
            probe_pose(
                joints + m * kJoints, kJoints, headers[m].t, room,
                reinterpret_cast<float (*)[4][4]>(from_ppu + m * kJoints * 16)
            );
        }
    }
    const u64 on_ppu = __builtin_ppc_get_timebase() - began;
    g_work.count = kMobys;
    g_work.in = address(headers);
    u64 on_spu = 0;
    for (u32 pass = 0; pass < kPasses; ++pass) {
        on_spu += run(kPoses);
    }
    Apart apart;
    compare(from_ppu, from_spu, kMobys * kJoints * 16, 16, apart);
    std::memset(from_spu, 0, kMobys * kJoints * 64);
    u64 in_fours = 0;
    for (u32 pass = 0; pass < kPasses; ++pass) {
        in_fours += run(kPosesInFours);
    }
    Apart apart_in_fours;
    compare(from_ppu, from_spu, kMobys * kJoints * 16, 16, apart_in_fours);
    say("%u mobys of %u joints posed: %.3f ms on the PPU alone, %.3f ms on one SPU with its reads "
        "and writes",
        static_cast<unsigned>(kMobys), static_cast<unsigned>(kJoints), ms(on_ppu) / kPasses,
        ms(on_spu) / kPasses);
    say("  the SPU's numbers: %u of %u floats differ, by %.2e of its record at most",
        static_cast<unsigned>(apart.floats), static_cast<unsigned>(kMobys * kJoints * 16),
        apart.most);
    say("  four floats at a time on the SPU: %.3f ms; %u floats differ, by %.2e at most",
        ms(in_fours) / kPasses, static_cast<unsigned>(apart_in_fours.floats),
        apart_in_fours.most);
    std::free(headers);
    std::free(joints);
    std::free(from_spu);
    std::free(from_ppu);
}

}  // namespace

int main() {
    g_report = std::fopen("/dev_hdd0/tmp/openrac-spu-probe.txt", "w");
    g_ticks_a_ms = static_cast<double>(sysGetTimebaseFrequency()) / 1000.0;
    say("timebase %.0f ticks a ms", g_ticks_a_ms);

    sysSpuInitialize(6, 0);  // refused when the process already has: no matter
    sysSpuImage image;
    s32 result = sysSpuImageImport(&image, spu_probe_elf, SPU_IMAGE_PROTECT);
    if (result != 0) {
        say("FAILED: sysSpuImageImport %08x", static_cast<unsigned>(result));
        return 1;
    }
    static const char kName[] = "openrac-probe";
    sysSpuThreadGroupAttribute group_attributes;
    std::memset(&group_attributes, 0, sizeof group_attributes);
    group_attributes.name = kName;
    group_attributes.nsize = sizeof kName;
    sys_spu_group_t group = 0;
    const u64 start_began = __builtin_ppc_get_timebase();
    result = sysSpuThreadGroupCreate(&group, 1, 100, &group_attributes);
    if (result != 0) {
        say("FAILED: sysSpuThreadGroupCreate %08x", static_cast<unsigned>(result));
        return 1;
    }
    sysSpuThreadAttribute attributes;
    std::memset(&attributes, 0, sizeof attributes);
    attributes.name = kName;
    attributes.nsize = sizeof kName;
    attributes.option = SPU_THREAD_ATTR_NONE;
    sysSpuThreadArgument arguments = {address(&g_work), 0, 0, 0};
    g_work.done = address(const_cast<u32*>(&g_done[0]));
    result = sysSpuThreadInitialize(&g_thread, group, 0, &image, &attributes, &arguments);
    if (result != 0) {
        say("FAILED: sysSpuThreadInitialize %08x", static_cast<unsigned>(result));
        return 1;
    }
    sysSpuThreadSetConfiguration(g_thread, SPU_SIGNAL1_OVERWRITE | SPU_SIGNAL2_OVERWRITE);
    result = sysSpuThreadGroupStart(group);
    if (result != 0) {
        say("FAILED: sysSpuThreadGroupStart %08x", static_cast<unsigned>(result));
        return 1;
    }
    const u64 first = run(kNothing);
    say("an SPU thread made, started and answering: %.2f ms (its first answer %.2f ms)",
        ms(__builtin_ppc_get_timebase() - start_began), ms(first));

    there_and_back("woken by a signal");
    run(kPoll);
    there_and_back("the SPU reading the work in a loop");
    run(kSignal);
    reads();
    instances();
    poses();

    if (!g_lost) {
        // The thread ends itself; it never says so, and the group's end is waited for instead.
        g_work.command = kExit;
        static_cast<volatile Work&>(g_work).round = g_work.round + 1;
        __asm__ volatile("sync");
        sysSpuThreadWriteSignal(g_thread, 0, 1);
    } else {
        sysSpuThreadGroupTerminate(group, 0);
    }
    u32 cause = 0;
    u32 status = 0;
    result = sysSpuThreadGroupJoin(group, &cause, &status);
    say("the group joined: result %08x, cause %u, status %u", static_cast<unsigned>(result),
        static_cast<unsigned>(cause), static_cast<unsigned>(status));
    sysSpuThreadGroupDestroy(group);
    sysSpuImageClose(&image);
    say(g_lost ? "ended with a failure" : "done");
    if (g_report != nullptr) {
        std::fclose(g_report);
    }
    // Straight out: the C library's own way out of a program built outside the port's tree reads
    // memory it has given back.
    sysProcessExit(g_lost ? 1 : 0);
}
