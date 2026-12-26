// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// A disc read in the background (openrac/disc_reads.h): a reader thread of its own, made at the
// first read and kept, reads into host memory; the game's thread takes the bytes. The reader is
// never joined while it might have ended: a join of a thread already gone threw on the console
// (std::system_error, the program's end) when a short read finished before its take.

#include "openrac/disc_reads.h"

#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <vector>

namespace {

// Made once and never destroyed: the reader may be waiting on it when the program ends.
struct Reader {
    std::mutex lock;
    std::condition_variable changed;
    std::thread thread;
    bool started = false;
    bool stopping = false;
    bool asked = false;  // a read for the reader
    bool done = false;   // the read asked for has ended
    unsigned int sector = 0;
    unsigned int count = 0;
    std::vector<unsigned char> bytes;
    int ok = 0;
    bool active = false;  // the game's thread: a read started and not yet taken
};

Reader& g = *new Reader;

void read_loop() {
    std::unique_lock lock(g.lock);
    for (;;) {
        g.changed.wait(lock, [] { return g.asked || g.stopping; });
        if (!g.asked) {
            return;
        }
        const unsigned int sector = g.sector;
        const unsigned int count = g.count;
        unsigned char* out = g.bytes.data();
        lock.unlock();
        const int ok = openrac_cdvd_read_host(sector, count, out);
        lock.lock();
        g.ok = ok;
        g.asked = false;
        g.done = true;
        g.changed.notify_all();
    }
}

// The program leaving with a read running waits for it: the reader uses the disc's file.
void stop_reader() {
    {
        std::lock_guard lock(g.lock);
        g.stopping = true;
    }
    g.changed.notify_all();
    try {
        if (g.thread.joinable()) {
            g.thread.join();
        }
    } catch (const std::system_error&) {
        // Already gone: nothing left to wait for.
    }
}

}  // namespace

extern "C" int openrac_disc_read_start(unsigned int sector, unsigned int count) {
    if (g.active || count == 0) {
        return 0;
    }
    try {
        g.bytes.resize(static_cast<std::size_t>(count) * 2048);
        if (!g.started) {
            g.thread = std::thread(read_loop);
            g.started = true;
            std::atexit(stop_reader);
        }
    } catch (const std::bad_alloc&) {
        openrac_disc_read_release();
        return 0;
    } catch (const std::system_error&) {
        openrac_disc_read_release();
        return 0;
    }
    {
        std::lock_guard lock(g.lock);
        g.sector = sector;
        g.count = count;
        g.ok = 0;
        g.done = false;
        g.asked = true;
    }
    g.changed.notify_all();
    g.active = true;
    return 1;
}

extern "C" int openrac_disc_read_active(void) {
    return g.active;
}

extern "C" int openrac_disc_read_busy(void) {
    if (!g.active) {
        return 0;
    }
    std::lock_guard lock(g.lock);
    return g.done ? 0 : 1;
}

extern "C" const unsigned char* openrac_disc_read_take(int* ok, unsigned int* size) {
    if (!g.active) {
        return nullptr;
    }
    std::unique_lock lock(g.lock);
    g.changed.wait(lock, [] { return g.done; });
    g.active = false;
    *ok = g.ok;
    *size = static_cast<unsigned int>(g.bytes.size());
    return g.bytes.data();
}

extern "C" void openrac_disc_read_release(void) {
    // A level's reads are megabytes: the memory goes back between them.
    std::vector<unsigned char>().swap(g.bytes);
}
