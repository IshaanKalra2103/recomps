// Sampling profiler for long frames (--hitch-log); see hitch_profiler.cpp.
#pragma once

#include <stdint.h>

namespace hitchprof {

// who: 0 = game (main) thread, 1 = render thread. Call on the thread itself.
void register_thread(int who);
// Print where both threads spent [t0, t1] (CLOCK_UPTIME_RAW nanoseconds).
void report(uint64_t t0, uint64_t t1);

}  // namespace hitchprof
