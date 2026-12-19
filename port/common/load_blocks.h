// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 the OpenRAC contributors

#pragma once

namespace openrac {

// While one is open, its thread is loading a level. On the PS3 the blocks of 256 KB or more that
// the thread allocates meanwhile are the system's and not the heap's (common/lv2_new.cpp), so
// that a level's data goes back to the system when the level goes; anywhere else it does nothing.
class LoadBlocks {
public:
#if defined(__lv2ppu__)
    LoadBlocks();
    ~LoadBlocks();
#else
    LoadBlocks() {}
    ~LoadBlocks() {}
#endif
    LoadBlocks(const LoadBlocks&) = delete;
    LoadBlocks& operator=(const LoadBlocks&) = delete;
};

}  // namespace openrac
