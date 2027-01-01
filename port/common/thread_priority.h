// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2027 the OpenRAC contributors
//
// A thread's priority on the PS3, for a thread that the frame waits for. The console's system
// gives each of the processor's two threads to the ready thread of the highest priority and shares
// out no time between them: one of a lower priority waits for as long as those above it have
// work, and one of the same priority for its turn. The program's first thread starts in the middle
// of the range and a thread the C++ library starts at its lowest end, with every other thread of
// the library's, so one drawing the frame waits while a helper's works (the render thread was seen
// to wait 0.9 s for its turn after a level's start). Such a thread takes the priority of the
// thread that made it. The other systems share their cores out between the threads, and there
// these functions do nothing.

#pragma once

#if defined(__lv2ppu__)
#include <sys/thread.h>
#endif

namespace openrac {

// A thread's priority as its system counts it, for set_this_thread_priority only.
struct ThreadPriority {
    int value = 0;
    bool known = false;  // False where the system is not asked, or did not answer.
};

// The calling thread's priority.
inline ThreadPriority this_thread_priority() {
#if defined(__lv2ppu__)
    sys_ppu_thread_t thread = 0;
    s32 value = 0;
    if (sysThreadGetId(&thread) == 0 && sysThreadGetPriority(thread, &value) == 0) {
        return {value, true};
    }
#endif
    return {};
}

// Gives the calling thread `priority`, if it is known.
inline void set_this_thread_priority(ThreadPriority priority) {
#if defined(__lv2ppu__)
    sys_ppu_thread_t thread = 0;
    if (priority.known && sysThreadGetId(&thread) == 0) {
        sysThreadSetPriority(thread, priority.value);
    }
#else
    (void)priority;
#endif
}

}  // namespace openrac
