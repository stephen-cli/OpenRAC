// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The PS3's operator new: a large block is the system's own, not the heap's, and so is a
// level's.
//
// The console's program has a fixed share of main memory and newlib's heap gives none of it back:
// what the heap grew to at its fullest stays the heap's, and what a level frees is free inside
// it in pieces. A level's load holds tens of megabytes for seconds (its vertices, indices and
// positions before the RSX has them), and after a flight they no longer fit in the room the
// level before left: the heap stood at 120 MB with 38 MB of it free while the system came down
// to 2 MB (docs/port/PS3.md, Main memory). Two kinds of block are therefore asked of the system
// (sysMemoryAllocate) and given back to it when they are freed:
//
// - a block of kLargeBlock bytes or more, in whole megabytes;
// - a block of kLoadBlock bytes or more that a thread allocates while it loads a level
//   (common/load_blocks.h), in pages of 64 KB: the level's own data, which goes when the level
//   does, and the load's copies.
//
// The blocks between the two sizes that a tick allocates and frees (a display list's copy is up
// to 3.5 MB) stay the heap's: a system call each would cost the tick more than the heap does.

#if defined(__lv2ppu__)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <new>

#include <sys/memory.h>
#include <unistd.h>

#include "common/load_blocks.h"
#include "common/log.h"
#include "common/stats.h"

namespace {

constexpr std::size_t kLargeBlock = std::size_t{4} << 20;
constexpr std::size_t kLoadBlock = std::size_t{256} << 10;
constexpr std::size_t kMegabyte = std::size_t{1} << 20;
constexpr std::size_t kPage = std::size_t{64} << 10;
// From here a block's allocation notes what the system has left (stats::note_memory_left).
constexpr std::size_t kNoted = std::size_t{256} << 10;

// The system's blocks held, by their first 64 KB of the 32-bit address space: a block's length
// in such pages there, 0 anywhere else. The system's blocks start at a multiple of 64 KB and the
// heap never holds one's pages, so a pointer is the system's when its entry is not 0.
std::atomic<std::uint16_t> g_pages[std::size_t{1} << 16];
std::atomic<std::size_t> g_held{0};
// How many level loads this thread is inside (openrac::LoadBlocks).
thread_local int t_loading = 0;

// A block of the system's for `size` bytes in pages of `page` bytes, or null when it has none.
void* take_system(std::size_t size, std::size_t page) {
    const std::size_t whole = (size + page - 1) & ~(page - 1);
    if (whole / kPage > UINT16_MAX) {
        return nullptr;
    }
    sys_mem_addr_t at = 0;
    const u64 flag = page == kMegabyte ? SYS_MEMORY_PAGE_SIZE_1M : SYS_MEMORY_PAGE_SIZE_64K;
    if (sysMemoryAllocate(whole, flag, &at) != 0 || at == 0) {
        return nullptr;
    }
    const std::uintptr_t address = static_cast<std::uintptr_t>(at);
    g_pages[address / kPage].store(
        static_cast<std::uint16_t>(whole / kPage), std::memory_order_release
    );
    g_held.fetch_add(whole, std::memory_order_relaxed);
    return reinterpret_cast<void*>(address);
}

// Gives `p` back to the system when it is a block of its; false for the heap's.
bool give_system(void* p) {
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(p);
    if (address % kPage != 0) {
        return false;
    }
    const std::size_t pages = g_pages[address / kPage].exchange(0, std::memory_order_acquire);
    if (pages == 0) {
        return false;
    }
    sysMemoryFree(static_cast<sys_mem_addr_t>(address));
    g_held.fetch_sub(pages * kPage, std::memory_order_relaxed);
    return true;
}

// Says in the session's log that no block of `size` bytes could be had, and with what left. With
// no lock and no allocation (log.h, "for the crash report"): the allocation that failed may be the
// log's own, inside its lock, where a line written the usual way waited on that lock for ever.
void tell_no_memory(std::size_t size) {
    const openrac::stats::ProcessMemory memory = openrac::stats::process_memory();
    char line[192];
    const int length = std::snprintf(
        line,
        sizeof line,
        "[error] out of memory: no room for a block of %lu bytes; the system has %lu MB left, the "
        "heap %lu MB free\n",
        static_cast<unsigned long>(size),
        static_cast<unsigned long>(memory.available >> 20),
        static_cast<unsigned long>(memory.heap_free >> 20)
    );
    const int file = openrac::log::file_descriptor();
    if (length > 0 && file >= 0) {
        (void) ::write(file, line, static_cast<std::size_t>(length));
    }
}

// Where a thread that could not have its memory stays, for good. Nothing better is known: a
// std::bad_alloc thrown on the console reaches no handler and faults; the library's exit
// (sysProcessExit) from the render thread left the game's thread running; and the system's own
// call (_sys_process_exit) returned, so that a loop around it took the processor from the
// console's own services and only the power button was left. Asleep, the picture stands as it
// did after the fault, the log's last line says why, and the console can still be restarted
// from outside.
[[noreturn]] void stay_out_of_memory() {
    for (;;) {
        usleep(1000000);
    }
}

void* take(std::size_t size) {
    if (size >= kLargeBlock || (size >= kLoadBlock && t_loading > 0)) {
        if (void* const block = take_system(size, size >= kLargeBlock ? kMegabyte : kPage)) {
            openrac::stats::note_memory_left();
            return block;
        }
    }
    void* const p = std::malloc(size != 0 ? size : 1);
    // The least the system had left is kept from the blocks that can move it (the heap grows by
    // such a block's size at most).
    if (size >= kNoted) {
        openrac::stats::note_memory_left();
    }
    return p;
}

}  // namespace

namespace openrac {

LoadBlocks::LoadBlocks() {
    ++t_loading;
}

LoadBlocks::~LoadBlocks() {
    --t_loading;
}

}  // namespace openrac

namespace openrac::stats {

std::uint64_t large_blocks_held() {
    return g_held.load(std::memory_order_relaxed);
}

}  // namespace openrac::stats

void* operator new(std::size_t size) {
    for (;;) {
        if (void* const p = take(size)) {
            return p;
        }
        const std::new_handler handler = std::get_new_handler();
        if (handler == nullptr) {
            tell_no_memory(size);
            stay_out_of_memory();
        }
        handler();
    }
}

void* operator new[](std::size_t size) {
    return operator new(size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    return take(size);
}

void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    return take(size);
}

void operator delete(void* p) noexcept {
    if (p != nullptr && !give_system(p)) {
        std::free(p);
    }
}

void operator delete[](void* p) noexcept {
    operator delete(p);
}

void operator delete(void* p, std::size_t) noexcept {
    operator delete(p);
}

void operator delete[](void* p, std::size_t) noexcept {
    operator delete(p);
}

#endif
