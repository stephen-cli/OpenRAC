// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors
//
// Asking the processor for memory a loop reads a few steps on. A walk of records that are not in
// the cache waits for each one in turn: the PS3's processor runs its instructions in order and
// stops for some thousand cycles at a line it has to fetch from memory, where a desktop's reads
// ahead by itself. Asked for ahead, the lines arrive while the loop works on the records before
// them. A hint only: any address may be given, and nothing is read or written by it.

#pragma once

namespace openrac {

// The line holding `address`, for reading.
inline void prefetch(const void* address) {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(address);
#else
    (void)address;
#endif
}

// The line holding `address`, for writing.
inline void prefetch_for_write(const void* address) {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(address, 1);
#else
    (void)address;
#endif
}

}  // namespace openrac
