// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// The PS3's operator new: a large block is the system's own, not the heap's.
//
// The console's program has a fixed share of main memory and newlib's heap gives none of it back:
// what the heap grew to at its fullest stays the heap's. A level's load holds tens of megabytes
// for seconds (its vertices, indices and positions before the RSX has them), and after a flight
// they no longer fit in the room the level before left, in pieces: the heap grew by 25 MB with 71
// MB of it free, and the system had 10 MB left, or none (docs/port/PS3.md, Main memory). A block
// of kLargeBlock bytes or more is therefore asked of the system (sysMemoryAllocate, whole
// megabytes) and given back to it when it is freed.

#if defined(__lv2ppu__)

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

#include <sys/memory.h>

#include "common/log.h"
#include "common/stats.h"

namespace {

// From here a block is the system's. Under it are the blocks a tick allocates and frees (a
// display list's copy is up to 3.5 MB): a system call each would cost the tick more than the heap.
constexpr std::size_t kLargeBlock = std::size_t{4} << 20;
constexpr std::size_t kPage = std::size_t{1} << 20;
// From here a block's allocation notes what the system has left (stats::note_memory_left).
constexpr std::size_t kNoted = std::size_t{256} << 10;
constexpr std::size_t kMostBlocks = 64;

struct Block {
    std::uintptr_t at = 0;
    std::size_t size = 0;
};

Block g_blocks[kMostBlocks];
// The addresses the system's blocks have had: a pointer outside is the heap's, without a look
// at the table.
std::atomic<std::uintptr_t> g_lowest{UINTPTR_MAX};
std::atomic<std::uintptr_t> g_highest{0};
std::atomic<std::size_t> g_held{0};
std::atomic_flag g_busy = ATOMIC_FLAG_INIT;

struct Hold {
    Hold() {
        while (g_busy.test_and_set(std::memory_order_acquire)) {
        }
    }
    ~Hold() {
        g_busy.clear(std::memory_order_release);
    }
};

// A block of the system's for `size` bytes, or null: the table is full or the system has none.
void* take_large(std::size_t size) {
    const std::size_t whole = (size + kPage - 1) & ~(kPage - 1);
    const Hold hold;
    Block* free_entry = nullptr;
    for (Block& block : g_blocks) {
        if (block.at == 0) {
            free_entry = &block;
            break;
        }
    }
    if (free_entry == nullptr) {
        return nullptr;
    }
    sys_mem_addr_t at = 0;
    if (sysMemoryAllocate(whole, SYS_MEMORY_PAGE_SIZE_1M, &at) != 0 || at == 0) {
        return nullptr;
    }
    const std::uintptr_t address = static_cast<std::uintptr_t>(at);
    *free_entry = {address, whole};
    if (address < g_lowest.load(std::memory_order_relaxed)) {
        g_lowest.store(address, std::memory_order_relaxed);
    }
    if (address + whole > g_highest.load(std::memory_order_relaxed)) {
        g_highest.store(address + whole, std::memory_order_relaxed);
    }
    g_held.fetch_add(whole, std::memory_order_relaxed);
    return reinterpret_cast<void*>(address);
}

// Gives `p` back to the system when it is a block of its; false for the heap's.
bool give_large(void* p) {
    const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(p);
    if (address < g_lowest.load(std::memory_order_relaxed)
        || address >= g_highest.load(std::memory_order_relaxed)) {
        return false;
    }
    const Hold hold;
    for (Block& block : g_blocks) {
        if (block.at == address) {
            sysMemoryFree(static_cast<sys_mem_addr_t>(address));
            g_held.fetch_sub(block.size, std::memory_order_relaxed);
            block = {};
            return true;
        }
    }
    return false;
}

void* take(std::size_t size) {
    if (size >= kLargeBlock) {
        if (void* const large = take_large(size)) {
            openrac::stats::note_memory_left();
            return large;
        }
    }
    void* const p = std::malloc(size != 0 ? size : 1);
    // The least the system had left is kept from the blocks that can move it (the heap grows by
    // such a block's size at most).
    if (size >= kNoted) {
        openrac::stats::note_memory_left();
    }
    if (p == nullptr) {
        // Said in the log before anything else: what follows a failed allocation on the console
        // is a stopped program with no word of why. One at a time, as the line's own text asks
        // for memory.
        static std::atomic_flag telling = ATOMIC_FLAG_INIT;
        if (!telling.test_and_set()) {
            const openrac::stats::ProcessMemory memory = openrac::stats::process_memory();
            openrac::log::error(
                "out of memory: no room for a block of {} bytes; the system has {} MB left, the "
                "heap {} MB free",
                size,
                memory.available >> 20,
                memory.heap_free >> 20
            );
            telling.clear();
        }
    }
    return p;
}

}  // namespace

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
            throw std::bad_alloc();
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
    if (p != nullptr && !give_large(p)) {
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
