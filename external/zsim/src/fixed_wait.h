/* (1.14.27): the part of a memory response that ends at a fixed time, whenever the request itself starts: the rest of a
 * timetable's hold window (memory.dram.timetable), a prefetched line's arrival. A core that starts a line request late,
 * because all its fill buffers are busy, moves the latency of the request with it, but not such a wait.
 * The core clears cyc before an access and reads it after; the memory side and the L2 prefetcher set it. */
#ifndef FIXED_WAIT_H_
#define FIXED_WAIT_H_
#include <algorithm>
#include <cstdint>
#include <cstdlib>
struct FixedWait {
    static inline thread_local uint64_t cyc = 0;
    /* system.hosts[].late_prefetch: arrival: every late prefetch's wait is a fixed one, not only a hold window's part of it */
    static bool all() { static const bool on = []{ const char* d = getenv("PIMID_FIXED_WAIT_ALL"); return d && atoi(d) != 0; }(); return on; }
    /* the response of a request that starts `late` cycles after the cycle it was looked up at */
    static uint64_t shift(uint64_t resp, uint64_t late) { return std::max(resp, resp - std::min(cyc, resp) + late); }
};
#endif  // FIXED_WAIT_H_
