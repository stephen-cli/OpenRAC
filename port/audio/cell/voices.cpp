// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The voices' SPU program (voice_job.h): a stretch of the mixer's voices played on one of the
// Cell's SPUs, with the code the mixer's own processor plays them with (audio/voice_core.h). It
// reads the queue until a job is there, takes the job's voices, fetches each voice's sound a
// few frames at a time as the voice comes to them, and writes the four sums and the voices
// back, then the count of jobs done.
//
// Built by the toolchain's SPU compiler (cmake/Window.cmake), not with the port's sources.

// clang-format off
// In this order: the SPU's own headers make a word of `vector`, which the library's headers
// cannot be read after.
#include <cstdint>
#include <cstring>

#include "audio/cell/voice_job.h"

#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <sys/spu_thread.h>
// clang-format on

using namespace openrac::audio::cell;

namespace {

constexpr std::uint32_t kTag = 1;

void wait_transfer() {
    mfc_write_tag_mask(1u << kTag);
    mfc_read_tag_status_all();
}

void get(void* local, std::uint32_t address, std::uint32_t bytes) {
    mfc_get(local, address, bytes, kTag, 0, 0);
    wait_transfer();
}

void put(void* local, std::uint32_t address, std::uint32_t bytes) {
    mfc_put(local, address, bytes, kTag, 0, 0);
    wait_transfer();
}

alignas(128) VoiceQueue queue;
alignas(128) JobVoice voices[kJobVoices];
alignas(128) int sums[kJobSums][kJobFrames];
alignas(128) std::uint32_t done[4];

}  // namespace

int main(std::uint64_t queue_at, std::uint64_t, std::uint64_t, std::uint64_t) {
    std::uint32_t finished = 0;
    for (;;) {
        get(&queue, static_cast<std::uint32_t>(queue_at), sizeof queue);
        if (queue.quit != 0) {
            spu_thread_exit(0);
        }
        if (finished == queue.queued) {
            continue;
        }
        const VoiceJob job = queue.job;
        // A job that is not one says nothing of itself: its count passes all the same.
        if (job.count != 0 && job.count <= kJobVoices && job.frames <= kJobFrames) {
            const std::uint32_t bytes = job.count * static_cast<std::uint32_t>(sizeof voices[0]);
            get(voices, job.voices, bytes);
            std::memset(sums, 0, sizeof sums);
            mix_voices(
                voices, job.count, job.frames, sums,
                [](void* to, std::uint32_t address, std::uint32_t wanted) {
                    get(to, address, wanted);
                }
            );
            put(sums, job.sums, sizeof sums);
            put(voices, job.voices, bytes);
        }
        finished = queue.queued;
        done[0] = finished;
        put(done, queue.done, sizeof done);
    }
    return 0;
}
